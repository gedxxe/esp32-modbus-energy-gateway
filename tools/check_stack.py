#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check ESP32-S3 task stacks from a completed MIDEA_STACK_AUDIT=1 build.

GCC reports frames after optimization. Direct calls are joined by assembler
symbol, with translation-unit scope for local names. The largest sum along any
reachable chain is an estimate: prebuilt SDK code and indirect calls require
budget allowances, and task context/interrupt headroom comes from the reserve.
ESP-IDF reports configured stack depths and high-water marks in bytes.
"""
import argparse
from collections import defaultdict
from dataclasses import dataclass, field
from itertools import groupby
from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "firmware/.pio/build"
RESERVE = 1024

# Rounded engineering estimates for the pinned Xtensa SDK, in bytes. A leaf
# allowance covers nested calls within that opaque library, including formatting
# it performs internally. Choose the allowance on the actual deepest path.
OPAQUE = (
    # HTTP client/ESP-TLS glue (1 KiB), record and handshake/X.509/ECC
    # processing (3 KiB). Record payload buffers are allocated on the heap.
    (r"^(esp_http_client_|esp_tls_)", 4096, "HTTP client + TLS"),
    (r"^(?:__real_)?mbedtls_(ssl|x509|pk|ecp|ecdsa|mpi)_", 3072, "TLS crypto"),
    (r"^(?:__real_)?mbedtls_", 768, "crypto primitives"),
    # newlib stdio (512), VFS dispatch (256), and LittleFS path/metadata
    # traversal plus flash callbacks (1536). Also covers indirect FileImpl
    # dispatch, which GCC cannot resolve from the base class.
    (r"^(?:_?fopen|(?:stat|lstat|opendir|readdir|mkdir|rmdir|rename|unlink)(?:_|$)|esp_(?:vfs_)?littlefs_)|"
     r"\b(?:FS|VFSImpl)::open\(",
     2304, "LittleFS/VFS path operation"),
    # Operations on an open file retain VFS and flash I/O frames but skip
    # the open path's pathname and metadata lookup.
    (r"^(?:_?f(?:close|read|write|seek|tell|stat)|closedir)|\bfs::File::",
     1024, "LittleFS/VFS open-file operation"),
    # newlib formatting plus nested numeric conversion, including floats.
    (r"printf|dtoa|^esp_log_write", 1280, "newlib formatting"),
    # NVS entry/page traversal, flash I/O and lock plumbing.
    (r"^nvs_", 1024, "NVS"),
)

# The caller retains its own compiled frame. These allowances describe the
# remaining dispatch/driver code when there is no emitted definition.
INDIRECT = (768, "indirect dispatch and callee")
EXTERNAL = (512, "other SDK/libc/ROM")
# Exact emitted symbols only. Each entry gives additional bytes beyond GCC's
# reported fixed frame and states the source of that bound.
DYNAMIC_BOUNDS = {
    # Arduino 3.3.11 Parsing.cpp rejects boundaries longer than 70 in
    # _parseRequest before it calls _parseForm. Its only VLA reserves 4 + 70 + 1
    # bytes for the boundary with framing and NUL (80 bytes with alignment).
    "_ZN9WebServer10_parseFormER13NetworkClientRK6Stringm": (80, "multipart boundary limit"),
}

# ArduinoJson 7.3.1 JsonDeserializer decrements NestingLimit every time it
# descends into an array element or object member (including skipped values).
# The default is 10, and all explicit limits in this firmware are at most 10.
# Allow two calls per nesting level plus two for the initial/terminal checks.
JSON_DESCENT = re.compile(r"ArduinoJson::.*::JsonDeserializer<.*>::(?:parse|skip)(?:Array|Object|Variant)\(")
JSON_CALL_LIMIT = 22

# The app builds its JSON replies and requests from fixed schemas (at most
# ten nested containers). Parsed input has the parser limit above. Collection
# cleanup, serialization and variant copying use at most two calls per level,
# plus two for entry and the deepest leaf. An inlined self-call descends a
# whole level. Revisit this bound if the firmware accepts or builds deeper trees.
JSON_TREE = re.compile(
    r"ArduinoJson::.*::(?:(?:VariantData|CollectionData)::clear\(|"
    r"VariantData::accept\(.*(?:JsonSerializer|JsonVariantCopier)|"
    r"VariantRefBase<[^>]+>::doSet\(.*JsonVariantConst)"
)
JSON_TREE_LIMIT = 22

# libstdc++ std::sort supplies __introsort_loop with 2 * floor(log2(n)).
# The reviewed Adaptive-LoRa callers are canonicalGroup (at most 8 elements)
# and selectFreshness (registry limited to 128), so at most 14 recursive calls.
SORT_DESCENT = re.compile(r"std::__introsort_loop\(.*(?:canonicalGroup|selectFreshness)\(")
SORT_LIMIT = 14

QUOTED = r'"((?:[^"\\]|\\.)*)"'
TITLE = re.compile(r"^graph: \{ title: " + QUOTED)
NODE = re.compile(r"^node: \{ title: " + QUOTED + r" label: " + QUOTED)
EDGE = re.compile(r"^edge: \{ sourcename: " + QUOTED + r" targetname: " + QUOTED)
FRAME = re.compile(r"^(\d+) bytes \(([^)]+)\)$")


def unquote(value):
    return re.sub(r'\\([\\"])', r"\1", value)


@dataclass
class Function:
    name: str
    frame: int
    kind: str
    calls: set = field(default_factory=set)


class Graph:
    def __init__(self):
        self.functions = {}
        self.names = {}
        self.calls = defaultdict(set)

    def load_unit(self, ci, su):
        frames = set()
        locations = set()
        for line in su.read_text(encoding="utf-8", errors="replace").splitlines():
            location, frame, kind = line.split("\t")
            match = re.fullmatch(r"(.+?:\d+:\d+):(.*)", location)
            if not match:
                raise ValueError(f"Unrecognized GCC stack record in {su.name}: {line[:40]}")
            amount, kind = int(frame), kind.replace(",", " ")
            frames.add((match[2], amount, kind))
            locations.add((match[1], amount, kind))

        lines = ci.read_text(encoding="utf-8", errors="replace").splitlines()
        title = TITLE.match(lines[0]) if lines else None
        if not title:
            raise ValueError(f"Missing GCC graph header in {ci}")
        unit = unquote(title[1])

        def key(symbol):
            prefix = unit + ":"
            return (ci, symbol[len(prefix):]) if symbol.startswith(prefix) else (None, symbol)

        for line in lines[1:]:
            if node := NODE.match(line):
                symbol, label = map(unquote, node.groups())
                ident = key(symbol)
                parts = label.split(r"\n")
                self.names[ident] = parts[0]
                frame = FRAME.fullmatch(parts[-1])
                if not frame:
                    continue
                size, kind = int(frame[1]), frame[2].replace(",", " ")
                # GCC can label an optimized clone differently in the two
                # formats. Its source location and reported frame still agree.
                if ((parts[0], size, kind) not in frames
                        and (parts[-2], size, kind) not in locations):
                    raise ValueError(f"GCC sidecars disagree on stack usage for {parts[0]} in {ci.name}")
                current = self.functions.get(ident)
                # Weak/inline definitions can be emitted by multiple units.
                # Keep the largest frame and all emitted callees, and never
                # replace a dynamic report with a static one.
                if current:
                    current.frame = max(current.frame, size)
                    if kind != "static":
                        current.kind = kind
                else:
                    self.functions[ident] = Function(parts[0], size, kind)
            elif edge := EDGE.match(line):
                caller, callee = map(unquote, edge.groups())
                self.calls[key(caller)].add(key(callee))
            elif line != "}" and line.strip():
                raise ValueError(f"Unrecognized GCC graph record in {ci.name}: {line[:40]}")

    @classmethod
    def load(cls, build):
        graph = cls()
        objects = sorted(path for path in build.rglob("*.o") if
                         path.name.endswith((".c.o", ".cc.o", ".cpp.o", ".cxx.o")))
        if not objects:
            raise ValueError(f"No C/C++ objects in {build}; build with MIDEA_STACK_AUDIT=1 first")
        for obj in objects:
            ci, su = obj.with_suffix(".ci"), obj.with_suffix(".su")
            if not ci.is_file() or not su.is_file():
                raise ValueError(f"Missing GCC sidecars for {obj.relative_to(build)}; rebuild with MIDEA_STACK_AUDIT=1")
            graph.load_unit(ci, su)
        for ident, function in graph.functions.items():
            function.calls.update(graph.resolve_alias(callee) for callee in graph.calls[ident])
        return graph

    def resolve_alias(self, ident):
        # GCC gives complete-object constructors/destructors (C1/D1) edges
        # but emits only their aliased base-object bodies (C2/D2).
        unit, symbol = ident
        if ident not in self.functions and symbol.startswith("_Z"):
            for match in re.finditer(r"[CD]1(?=[EI])", symbol):
                alias = (unit, symbol[:match.end() - 1] + "2" + symbol[match.end():])
                if alias in self.functions:
                    return alias
        return ident

    def select(self, prefix):
        matches = [ident for ident, fn in self.functions.items() if fn.name.startswith(prefix)]
        if not matches:
            raise ValueError(f"No compiled entry matching {prefix}")
        return matches

    def name(self, ident):
        fn = self.functions.get(ident)
        name = fn.name if fn else self.names.get(ident, ident[1])
        if "_M_invokeE" in ident[1] and name.startswith(") [with "):
            return "std::function invoke " + name[2:]
        return name


@dataclass(frozen=True)
class Peak:
    frames: int
    margin: int
    chain: tuple
    allowance: str = ""

    @property
    def total(self):
        return self.frames + self.margin


def opaque(ident, name, caller):
    symbol = ident[1]
    # A virtual FS::open or File method dispatches into the same VFS chain
    # as the corresponding opaque direct call. Retain that specific budget.
    subject = caller if symbol == "__indirect_call" else name
    for pattern, size, reason in OPAQUE:
        if re.search(pattern, symbol) or re.search(pattern, subject):
            return size, reason
    if symbol == "__indirect_call":
        return INDIRECT
    return EXTERNAL


def worst_chain(graph, roots):
    """Return the most expensive reachable chain and any invalid paths."""
    active, cached = {}, {}
    issues = set()

    def visit(ident, json_calls=JSON_CALL_LIMIT, tree_depth=JSON_TREE_LIMIT,
              sort_depth=SORT_LIMIT, caller=""):
        name = graph.name(ident)
        state = (ident, json_calls, tree_depth, sort_depth)
        if state in active:
            cycle = list(active)[active[state]:] + [state]
            issues.add("recursion: " + " -> ".join(graph.name(member[0]) for member in cycle))
            return Peak(0, 0, ())
        if state in cached:
            return cached[state]

        fn = graph.functions.get(ident)
        if fn is None:
            margin, reason = opaque(ident, name, caller)
            return Peak(0, margin, (name,), reason)

        size = fn.frame
        if fn.kind != "static":
            if ident[1] in DYNAMIC_BOUNDS:
                size += DYNAMIC_BOUNDS[ident[1]][0]
            else:
                issues.add(f"{fn.kind} stack frame ({size} reported bytes): {name}")
        active[state] = len(active)
        children = []
        for callee in fn.calls:
            remaining, depth, sort = json_calls, tree_depth, sort_depth
            callee_name = graph.name(callee)
            if JSON_DESCENT.search(name) and JSON_DESCENT.search(callee_name):
                if not remaining:
                    continue
                remaining -= 1
            elif JSON_TREE.search(name) and JSON_TREE.search(callee_name):
                step = 2 if callee == ident else 1
                if depth < step:
                    continue
                depth -= step
            elif callee == ident and SORT_DESCENT.search(name):
                if not sort:
                    continue
                sort -= 1
            children.append(visit(callee, remaining, depth, sort, name))
        deepest = max(children, key=lambda child: (child.total, child.frames, child.chain),
                      default=Peak(0, 0, ()))
        del active[state]
        peak = Peak(size + deepest.frames, deepest.margin, (name,) + deepest.chain, deepest.allowance)
        cached[state] = peak
        return peak

    return max(map(visit, roots), key=lambda peak: peak.total), sorted(issues)


def source(relative_file):
    return (ROOT / "firmware/src" / relative_file).read_text(encoding="utf-8")


def stack_value(relative_file, expression):
    contents = source(relative_file)
    match = re.search(expression, contents)
    if not match:
        raise ValueError(f"Stack setting changed in {relative_file}; update the task table")
    value = match[1]
    if value.isdecimal():
        return int(value)
    constant = re.search(r"\b" + re.escape(value) + r"\s*=\s*(\d+)\b", contents)
    if not constant:
        raise ValueError(f"Cannot resolve {value} in {relative_file}")
    return int(constant[1])


def task_stack(relative_file, task):
    return stack_value(relative_file, r'xTaskCreate(?:PinnedToCore)?\([^,]+,\s*"'
                       + re.escape(task) + r'"\s*,\s*(\w+)')


def print_budget(name, budget, peak, issues, reserve):
    spare = budget - peak.total
    status = "PASS" if spare >= reserve and not issues else "FAIL"
    print(f"{status} {name}: stack={budget} frames={peak.frames} margin={peak.margin} "
          f"peak={peak.total} spare={spare} reserve={reserve}")
    if peak.allowance:
        print(f"  SDK allowance: {peak.allowance}")
    chain = []
    for function, calls in groupby(peak.chain):
        count = sum(1 for _ in calls)
        chain.append(f"{function} ({count} frames)" if count > 1 else function)
    print("  " + " -> ".join(chain))
    for issue in issues:
        print(f"  {issue}")
    return status == "PASS"



ENVIRONMENTS = ("heltec_v3", "heltec_v3_adaptive", "heltec_v3_adaptive_rotation")


def tasks(graph, env):
    adaptive = env != "heltec_v3"
    entries = [
        ("oled", "app/oled_status.cpp", "void gw::{anonymous}::task("),
    ]
    if adaptive:
        entries += [
            ("alora-storage", "adaptive/runtime.cpp", "void gw::adaptive::{anonymous}::storageTask("),
            ("alora-radio", "adaptive/runtime.cpp", "void gw::adaptive::{anonymous}::radioTask("),
            ("gw-website", "adaptive/website.cpp", "void gw::adaptive::website::{anonymous}::task("),
        ]
    else:
        entries += [
            ("storage-owner", "app/runtime.cpp", "void gw::storageTask("),
            ("radio-owner", "app/runtime.cpp", "void gw::radioTask("),
        ]
    for name, path, entry in entries:
        yield name, task_stack(path, name), graph.select(entry), None

    # Pinned pioarduino esp32s3/sdkconfig CONFIG_ARDUINO_LOOP_STACK_SIZE.
    yield "loopTask", 8192, graph.select("void loopTask("), None

    path = "web/server.cpp"
    routes = re.search(
        r"#if defined\(GATEWAY_STACK_ADAPTIVE\)\s*httpd_uri_t routes\[\](.*?)"
        r"#else\s*httpd_uri_t routes\[\](.*?)#endif", source(path), re.S)
    if not routes:
        raise ValueError("Gateway HTTP route tables changed")
    adaptive_routes, wire_routes = routes.groups()
    handlers = re.findall(r"HTTP_\w+,\s*(\w+),", adaptive_routes if adaptive else wire_routes)
    if not handlers:
        raise ValueError("Cannot find Gateway HTTP routes")
    roots = [ident for handler in handlers for ident in graph.select(f"esp_err_t gw::{{anonymous}}::{handler}(")]
    # ESP-IDF httpd task, request parsing and URI dispatcher remain live under
    # each handler. Budget 1 KiB for that precompiled dispatch prefix.
    yield "httpd", stack_value(path, r"c\.stack_size\s*=\s*(\d+)"), roots, ("ESP-IDF httpd dispatch", 1024)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("env", choices=ENVIRONMENTS)
    parser.add_argument("--build-dir", type=Path, default=BUILD,
                        help="PlatformIO build root containing the environment directory")
    parser.add_argument("--reserve", type=int, default=RESERVE)
    args = parser.parse_args()
    if args.reserve < 0:
        parser.error("--reserve must be nonnegative")

    try:
        graph = Graph.load(args.build_dir / args.env)
        print(f"{args.env} task stack budgets (bytes)")
        result = True
        for name, budget, roots, prefix in tasks(graph, args.env):
            peak, issues = worst_chain(graph, roots)
            if prefix:
                label, overhead = prefix
                peak = Peak(peak.frames, peak.margin + overhead, (label,) + peak.chain,
                            f"{label} ({overhead}) + {peak.allowance or 'compiled callees'}")
            result &= print_budget(name, budget, peak, issues, args.reserve)
        return 0 if result else 1
    except (OSError, ValueError) as exc:
        print(f"Stack audit error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
