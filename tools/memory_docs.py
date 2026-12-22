#!/usr/bin/env python3
"""Memory figures and their numbers.

memory_docs.py                    draw docs/assets/memory-*.svg and fill the tables of
                                  docs/MEMORY.md and docs/id/MEMORY.md
memory_docs.py measure ELF MAP    refresh docs/memory/measured.json from a build
memory_docs.py check ELF MAP      fail when that build no longer matches the file

docs/memory/budget.json is written by hand: tasks, queues, temporary users and
measurements. Entries with "symbols" take their size from the build. Entries with
"check" name a source file and a text that must still be in it, so a changed stack
or queue stops the documentation check.
This file is the same in the Client and the Gateway repository.
"""
import html, json, re, struct, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DATA, OUT = ROOT / "docs/memory", ROOT / "docs/assets"
KIB = 1024

# ESP32-S3 internal memory. Sources: soc/esp32s3/include/soc/soc.h and
# heap/port/esp32s3/memory_layout.c of the pinned SDK, 16 KiB instruction and
# 32 KiB data cache.
IRAM_LOW, IRAM_START = 0x40370000, 0x40374000
DRAM_LOW, ROM_AREA, DRAM_HIGH = 0x3FC88000, 0x3FCE9710, 0x3FCF0000
SEPARATE_END, DRAM_END = 0x3FCF8000, 0x3FD00000
RTC_FAST, RTC_SLOW, RTC_SIZE = 0x600FE000, 0x50000000, 8 * KIB

INK, SOFT, RULE, PAPER = "#111111", "#4d4d4d", "#8a8a8a", "#ffffff"
# Fill, line. Blue, orange and green pass the colour vision check as a set; the
# hatches keep the groups apart in a black and white print.
GROUPS = {
    "core0": ("#d6e6fa", "#1f64b5", "Core 0 only"),
    "core1": ("#fcdfd0", "#b9501c", "Core 1 only"),
    "both": ("#cdeedd", "#12784f", "Shared by both cores"),
    "sdk": ("#e9e9ec", "#5b5b66", "SDK: scheduler, Wi-Fi, TCP/IP"),
    "code": ("#f5f0df", "#7a6a2f", "Program code and caches"),
    "unknown": ("#ffffff", "#777777", "In use, owner not measured"),
    "free": ("#ffffff", "#111111", "Free at idle"),
}

# Advance widths of Times Roman (1/1000 em), used to place and shorten labels.
W = dict(zip(map(chr, range(32, 127)), (
    250, 333, 408, 500, 500, 833, 778, 180, 333, 333, 500, 564, 250, 333, 250, 278, 500, 500, 500, 500, 500, 500, 500, 500,
    500, 500, 278, 278, 564, 564, 564, 444, 921, 722, 667, 667, 722, 611, 556, 722, 722, 333, 389, 722, 611, 889, 722, 722,
    556, 722, 667, 556, 611, 722, 722, 944, 722, 722, 611, 333, 278, 333, 469, 500, 333, 444, 500, 444, 500, 444, 333, 500,
    500, 278, 278, 500, 278, 778, 500, 500, 500, 500, 333, 389, 278, 500, 500, 722, 500, 500, 444, 480, 200, 480, 541)))


def runs(text):
    """Split 'H_{free} = 5^{2} *x*' into (text, style) with style '', 'sub', 'sup', 'it'."""
    out = []
    for m in re.finditer(r"_\{(.*?)\}|\^\{(.*?)\}|\*(.+?)\*|([^_^*]+|[_^*])", text):
        style = "sub" if m[1] is not None else "sup" if m[2] is not None else "it" if m[3] is not None else ""
        out.append((next(g for g in m.groups() if g is not None), style))
    return out


def width(text, size, bold=False):
    total = 0
    for part, style in runs(text):
        total += sum(W.get(c, 560) for c in part) * (0.7 if style in ("sub", "sup") else 1)
    return total / 1000 * size * (1.06 if bold else 1)


def sci(n, unit="B", digits=2):
    """12345 -> 1.23 x 10^{4} B"""
    if n < 1000:
        return f"{n}\u00a0{unit}"
    e = len(str(abs(int(n)))) - 1
    m = f"{n / 10 ** e:.{digits}f}"
    if m.startswith("10"):
        m, e = f"{1:.{digits}f}", e + 1
    return f"{m}\u00a0×\u00a010^{{{e}}}\u00a0{unit}".strip("\u00a0")


class Figure:
    def __init__(self, name, w, h, title, caption):
        self.name, self.w, self.title, self.parts = name, w, title, []
        self.caption, self.body = caption, h
        self.lines = self.wrap(caption, 19, w - 80)
        self.h = h + 26 + 25 * len(self.lines)

    @staticmethod
    def wrap(text, size, limit, bold=False):
        lines, line = [], ""
        for word in text.split(" "):
            trial = (line + " " + word).strip()
            if line and width(trial, size, bold) > limit:
                lines.append(line)
                line = word
            else:
                line = trial
        return lines + [line]

    def rect(self, x, y, w, h, fill=PAPER, line=INK, lw=1.0, dash="", hatch=None):
        d = f' stroke-dasharray="{dash}"' if dash else ""
        self.parts.append(f'<rect x="{x:.1f}" y="{y:.1f}" width="{w:.1f}" height="{h:.1f}" fill="{fill}" stroke="{line}" stroke-width="{lw}"{d}/>')
        if hatch:
            self.parts.append(f'<rect x="{x:.1f}" y="{y:.1f}" width="{w:.1f}" height="{h:.1f}" fill="url(#{hatch})"/>')

    def line(self, points, color=INK, lw=1.0, dash="", arrow=False):
        d = f' stroke-dasharray="{dash}"' if dash else ""
        a = ' marker-end="url(#arrow)"' if arrow else ""
        self.parts.append(f'<polyline points="{" ".join(f"{x:.1f},{y:.1f}" for x, y in points)}" fill="none" stroke="{color}" stroke-width="{lw}"{d}{a}/>')

    def text(self, x, y, s, size=17, color=INK, bold=False, anchor="start", rotate=None, halo=False):
        spans, shift = [], 0
        for part, style in runs(s):
            step = {"sub": 0.22, "sup": -0.36}.get(style, 0) * size
            attrs = f' dy="{step - shift:.1f}"' if step != shift else ""
            shift = step
            if style in ("sub", "sup"):
                attrs += f' font-size="{size * 0.7:.1f}"'
            if style == "it":
                attrs += ' font-style="italic"'
            spans.append(f"<tspan{attrs}>{html.escape(part)}</tspan>" if attrs else html.escape(part))
        more = ' font-weight="700"' if bold else ""
        if anchor != "start":
            more += f' text-anchor="{anchor}"'
        if rotate is not None:
            more += f' transform="rotate({rotate} {x:.1f} {y:.1f})"'
        if halo:
            more += f' stroke="{PAPER}" stroke-width="4" paint-order="stroke"'
        self.parts.append(f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" fill="{color}"{more}>{"".join(spans)}</text>')

    def save(self):
        y = self.body + 26
        self.line([(40, self.body), (self.w - 40, self.body)], RULE, 0.8)
        for n, line in enumerate(self.lines):
            self.text(40, y + 25 * n, line, 19)
        plain = lambda s: re.sub(r"_\{(.*?)\}|\^\{(.*?)\}|\*(.+?)\*", lambda m: m[1] or m[2] or m[3], s)
        hatches = "".join(
            f'<pattern id="{i}" width="{s}" height="{s}" patternUnits="userSpaceOnUse" patternTransform="rotate({a})"><line x1="0" y1="0" x2="0" y2="{s}" stroke="{c}" stroke-width="{lw}"/></pattern>'
            for i, s, a, c, lw in (("h45", 9, 45, "#7a6a2f", 0.8), ("h135", 9, 135, "#5b5b66", 0.8), ("used0", 6, 45, "#1f64b5", 1.6), ("used1", 6, 135, "#b9501c", 1.6), ("unk", 12, 45, "#b0b0b0", 0.8)))
        svg = (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {self.w} {self.h}" width="{self.w}" height="{self.h}" role="img" aria-labelledby="t d" '
               f'''font-family="'Times New Roman', Times, 'Liberation Serif', 'Nimbus Roman', serif">'''
               f'<title id="t">{html.escape(plain(self.title))}</title><desc id="d">{html.escape(plain(self.caption))}</desc>'
               f'<defs>{hatches}<marker id="arrow" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="8" markerHeight="8" orient="auto"><path d="M0 1 L9 5 L0 9 z" fill="{INK}"/></marker></defs>'
               f'<rect width="{self.w}" height="{self.h}" fill="{PAPER}"/>' + "".join(self.parts) + "</svg>\n")
        path = OUT / f"memory-{self.name}.svg"
        if not path.exists() or path.read_text(encoding="utf-8") != svg:
            path.write_text(svg, encoding="utf-8", newline="\n")


# --- numbers from a build ---------------------------------------------------

LIBRARIES = (("freertos", "Scheduler"), ("net80211|libpp|phy|wpa_supp|esp_wifi|libcore|coexist|smartconfig|mesh", "Wi-Fi"),
             ("lwip|esp_netif", "TCP/IP"))


def elf_sections(path):
    raw = path.read_bytes()
    off, size, count, names = struct.unpack_from("<I", raw, 32)[0], *struct.unpack_from("<HHH", raw, 46)
    head = [struct.unpack_from("<10I", raw, off + i * size) for i in range(count)]
    table = head[names]
    name = lambda n: raw[table[4] + n:raw.index(b"\0", table[4] + n)].decode()
    return {name(h[0]): dict(address=h[3], size=h[5]) for h in head if h[3] and h[5]}


def elf_symbols(path, wanted):
    """Sizes of the named static objects. The compiler may add a suffix such as $0."""
    raw = path.read_bytes()
    off, size, count = struct.unpack_from("<I", raw, 32)[0], *struct.unpack_from("<HH", raw, 46)
    head = [struct.unpack_from("<10I", raw, off + i * size) for i in range(count)]
    found = {}
    for table in (h for h in head if h[1] == 2):
        names = head[table[6]][4]
        for at in range(table[4], table[4] + table[5], 16):
            name, _, length, info = struct.unpack_from("<IIIB", raw, at)
            if length and info & 15 == 1:
                text = re.sub(r"[.$]\d+$", "", raw[names + name:raw.index(b"\0", names + name)].decode())
                if text in wanted:
                    found[text] = found.get(text, 0) + length
    missing = sorted(set(wanted) - set(found))
    if missing:
        sys.exit(f"docs/memory/budget.json: not in this build: {', '.join(missing)}")
    return dict(sorted(found.items()))


def map_objects(path, spans):
    """Bytes of .data and .bss per owner, from the input sections in the linker map."""
    owners = {}
    text = path.read_text(encoding="utf-8", errors="replace")
    text = text[text.index("Linker script and memory map"):]
    for m in re.finditer(r"^ (?:\.\S+|COMMON)\s+0x([0-9a-f]+)\s+0x([0-9a-f]+) (.+)$", text, re.M):
        address, size, source = int(m[1], 16), int(m[2], 16), m[3].replace("\\", "/")
        if not size or not any(a <= address < b for a, b in spans):
            continue
        library = source.split("/")[-1].split("(")[0]
        owner = next((name for pattern, name in LIBRARIES if re.search(pattern, library)), None)
        if not owner:
            owner = "Application" if re.search(r"/src/|FortMeter|AdaptiveLoRa|adaptive", source) and "framework" not in source else "Other libraries"
        owners[owner] = owners.get(owner, 0) + size
    # The map lists merged strings more than once, so the rest is a difference.
    owners["Other libraries"] = sum(b - a for a, b in spans) - sum(n for o, n in owners.items() if o != "Other libraries")
    return owners


def measure(elf, linker_map, symbols):
    s = elf_sections(Path(elf))
    data, bss = s[".dram0.data"], s[".dram0.bss"]
    heap = (bss["address"] + bss["size"] + 7) & ~7
    code = sum(s[n]["size"] for n in (".iram0.vectors", ".iram0.text", ".iram0.text_end") if n in s)
    fast = s.get(".rtc.force_fast", {}).get("size", 0)
    slow = sum(v["size"] for v in s.values() if RTC_SLOW <= v["address"] < RTC_SLOW + RTC_SIZE)
    spans = [(x["address"], x["address"] + x["size"]) for x in (data, bss)]
    return dict(
        code=code, codeInDram=data["address"] - DRAM_LOW, data=data["size"], bss=bss["size"],
        dataStart=data["address"], bssStart=bss["address"], heapStart=heap,
        heap=[ROM_AREA - heap, DRAM_HIGH - ROM_AREA, SEPARATE_END - DRAM_HIGH, RTC_SIZE - 40 - fast],
        rtcFastStatic=fast, rtcSlowStatic=slow, symbols=elf_symbols(Path(elf), symbols), staticByOwner=dict(sorted(map_objects(Path(linker_map), spans).items(), key=lambda kv: -kv[1])))


# --- figures ----------------------------------------------------------------


def address_map(m, b):
    scale = 1.62 / KIB
    f = Figure("map", 1200, 1010, f"Internal RAM of the {b['name']}", b["captions"]["map"])
    x, w, y = 390, 330, 70
    f.text(x + w / 2, 40, "Internal SRAM, 512 KiB", 21, bold=True, anchor="middle")
    f.text(x - 14, 40, "Data bus", 16, SOFT, anchor="end")
    f.text(x - 150, 40, "Instruction bus", 16, SOFT, anchor="end")
    heap = m["heap"]
    blocks = [
        (16 * KIB, "code", "Instruction cache", None, IRAM_LOW, "h135"),
        (16 * KIB, "code", "Program code (IRAM)", None, IRAM_START, "h45"),
        (m["codeInDram"], "code", "Program code (IRAM), continued", DRAM_LOW, IRAM_START + 16 * KIB, "h45"),
        (m["bssStart"] - m["dataStart"], "both", "Static data, *.data*", m["dataStart"], None, None),
        (m["heapStart"] - m["bssStart"], "both", "Static data, *.bss*", m["bssStart"], None, None),
        (heap[0], "free", "Heap area 1, main RAM", m["heapStart"], None, None),
        (heap[1], "free", "Heap area 2, boot ROM area reused", ROM_AREA, None, None),
        (heap[2], "free", "Heap area 3, separate SRAM", DRAM_HIGH, None, None),
        (32 * KIB, "code", "Data cache", SEPARATE_END, None, "h135"),
    ]
    marks = {}
    for size, group, name, dbus, ibus, hatch in blocks:
        h = size * scale
        fill, edge, _ = GROUPS[group]
        f.rect(x, y, w, h, fill, INK, 1.1, hatch=hatch)
        f.line([(x - 8, y), (x, y)])
        if dbus:
            f.text(x - 14, y + 5, f"0x{dbus:08X}", 15, anchor="end")
        if ibus:
            f.text(x - 150, y + 5, f"0x{ibus:08X}", 15, anchor="end")
        mid = y + h / 2 + 6
        f.text(x + w / 2, mid, name, 17, anchor="middle", halo=bool(hatch))
        f.text(x + w + 74, mid, f"{sci(size)}  ({size / KIB:.1f} KiB)", 17)
        marks[name] = (y, y + h)
        y += h
    f.line([(x - 8, y), (x, y)])
    f.text(x - 14, y + 5, f"0x{DRAM_END:08X}", 15, anchor="end")

    def brace(top, bottom, label, at):
        f.line([(at, top + 2), (at + 10, top + 2), (at + 10, bottom - 2), (at, bottom - 2)], SOFT, 1.1)
        f.text(at + 32, (top + bottom) / 2, label, 16, SOFT, anchor="middle", rotate=90)
    names = [n[2] for n in blocks]
    brace(marks[names[0]][0], marks[names[1]][1], "SRAM0", 992)
    brace(marks[names[2]][0], marks[names[6]][1], "SRAM1: one memory on both buses, 416 KiB", 992)
    brace(marks[names[7]][0], marks[names[8]][1], "SRAM2", 992)
    brace(marks[names[5]][0], marks[names[7]][1], "heap: areas are tried in the order 1, 2, 3, 4", 1050)
    # RTC memory, drawn apart because it is not part of the 512 KiB
    y = 70 + 512 * KIB * scale + 38
    f.text(x + w / 2, y - 10, "RTC memory, 2 × 8 KiB", 17, bold=True, anchor="middle")
    f.rect(x, y, w, 26, PAPER, INK, 1.1)
    f.text(x + w / 2, y + 18, "Heap area 4, RTC fast" if heap[3] > 4096 else "RTC fast: static data, rest heap area 4", 16, anchor="middle")
    f.text(x - 14, y + 18, f"0x{RTC_FAST:08X}", 15, anchor="end")
    f.text(x + w + 74, y + 18, f"{sci(heap[3])} heap, no DMA", 17)
    f.line([(x - 8, y), (x, y)])
    y += 26
    f.rect(x, y, w, 24, GROUPS["both"][0] if m["rtcSlowStatic"] > 1000 else PAPER, INK, 1.1)
    f.text(x + w / 2, y + 17, b["rtcSlow"]["label"], 15, anchor="middle")
    f.text(x - 14, y + 17, f"0x{RTC_SLOW:08X}", 15, anchor="end")
    f.text(x + w + 74, y + 17, f"{sci(m['rtcSlowStatic'])} used", 17)
    f.save()


def rows_of(m, b):
    """Every byte of the 512 KiB plus RTC fast heap, by the core that uses it."""
    known = {g: [] for g in GROUPS}
    for item in b["static"] + b["tasks"] + b["queues"] + b["heap"]:
        size, pair = item.get("bytes") or item["stack"], item["name"][:-1]
        if item["name"] in ("ipc1", "idle1"):  # one block for the same task on both cores
            known["sdk"] = [(f"{pair}0, {pair}1", n + size) if name == f"{pair}0" else (name, n) for name, n in known["sdk"]]
        else:
            known[item["group"]].append((item["name"], size))
    static = m["dataStart"], m["heapStart"]
    listed = sum(i["bytes"] for i in b["static"])
    owners = m["staticByOwner"]
    sdk = sum(owners.get(n, 0) for n in ("Scheduler", "Wi-Fi", "TCP/IP"))
    known["sdk"] += [("Wi-Fi, static", owners.get("Wi-Fi", 0)), ("Scheduler, static", owners.get("Scheduler", 0)), ("TCP/IP, static", owners.get("TCP/IP", 0))]
    rest = static[1] - static[0] - listed - sdk
    known["both"].append(("Other static data", rest))
    known["code"] += [("Program code", 16 * KIB + m["codeInDram"]), ("Data cache", 32 * KIB), ("Instruction cache", 16 * KIB)]
    heap = sum(m["heap"])
    used = sum(i.get("bytes") or i["stack"] for i in b["tasks"] + b["queues"] + b["heap"])
    idle = b["idle"]["low"]
    known["unknown"].append(("Heap in use, owner not measured", heap - used - idle))
    known["free"].append(("Free heap at idle", idle))
    assert rest >= 0 and heap - used - idle >= 0, (rest, heap - used - idle)
    return known


def blocks(m, b):
    known = rows_of(m, b)
    total = sum(n for rows in known.values() for _, n in rows)
    f = Figure("blocks", 1200, 1130, f"Use of the internal RAM of the {b['name']}", b["captions"]["blocks"])
    left, span, y = 150, 1010, 50
    per = 980 / total  # pixels of height for one byte over the full width
    f.text(left, 32, "Every block has an area proportional to its size. The list below follows each row from left to right, including blocks too narrow for a number.", 17, SOFT)
    footnotes = []
    for group, rows in known.items():
        rows = sorted((r for r in rows if r[1]), key=lambda r: -r[1])
        size = sum(n for _, n in rows)
        if not size:
            continue
        fill, edge, label = GROUPS[group]
        # a row lower than 34 px could not hold a label
        h = size * per
        x = left
        for n, line in enumerate(Figure.wrap(label, 16, left - 24)):
            f.text(left - 14, y + 18 + 17 * n, line, 16, anchor="end", bold=True)
        f.text(left - 14, y + 18 + 17 * len(Figure.wrap(label, 16, left - 24)), f"{size / KIB:.1f} KiB", 15, SOFT, anchor="end")
        small = []
        for name, n in rows:
            w = span * n / size
            hatch = {"code": "h45" if "code" in name.lower() else "h135", "unknown": "unk"}.get(group)
            f.rect(x, y, w, h, fill, edge, 1.1, dash="6 4" if group == "free" else "", hatch=hatch)
            lines = Figure.wrap(name, 16, w - 10)
            if max(width(line, 16) for line in lines + [sci(n)]) <= w - 10 and 18 * (len(lines) + 1) <= h - 4:
                top = y + h / 2 - 9 * (len(lines) + 1) + 14
                for k, line in enumerate(lines):
                    f.text(x + w / 2, top + 18 * k, line, 16, anchor="middle", halo=bool(hatch))
                f.text(x + w / 2, top + 18 * len(lines), sci(n), 15, SOFT, anchor="middle", halo=bool(hatch))
            else:
                small.append((x + w / 2, w, name, n))
            x += w
        for cx, w, name, n in small:
            footnotes.append((name, n))
            tag = str(len(footnotes))
            if w > width(tag, 13) + 4:
                f.text(cx, y + h / 2 + 5, tag, 13, anchor="middle")
        y += h + 9
    # numbered blocks
    y += 14
    line, lines = "", []
    for n, (name, size) in enumerate(footnotes, 1):
        part = f"{n}  {name}, {size:,} B;".replace(",", " ", 0)
        if width(line + "  " + part, 15) > span + 100:
            lines.append(line)
            line = part
        else:
            line = (line + "   " + part).strip()
    lines.append(line)
    for n, text in enumerate(lines):
        f.text(left - 100, y + 18 * n, text.rstrip(";") if n == len(lines) - 1 else text, 15, SOFT)
    f.body = int(y + 18 * len(lines) + 6)
    f.h = f.body + 26 + 25 * len(f.lines)
    f.save()


def cores(m, b):
    pick = lambda c: sorted((t for t in b["tasks"] if t["core"] == c), key=lambda t: (-t["priority"], t["name"]))
    left, right, either, shared = pick("0"), pick("1"), pick("any"), b["shared"]
    row, step, top = 46, 62, 92
    rows = max(len(left), len(right) + (len(either) + 1.6 if either else 0))
    f = Figure("cores", 1200, int(top + max(rows * row, len(shared) * step) + 18), f"Tasks and stacks of the {b['name']} on both cores", b["captions"]["cores"])
    scale = 154 / 16384

    def panel(x, title, tasks, y):
        f.text(x, y - 12, title, 19, bold=True)
        for t in tasks:
            fill, edge, _ = GROUPS[t["group"]]
            used = t.get("used")
            f.text(x, y + 17, str(t["priority"]), 16, SOFT)
            f.text(x + 28, y + 17, t["name"], 17)
            f.text(x + 28, y + 35, sci(t["stack"]) + (f", used {sci(used)}" if used else ""), 14, SOFT)
            f.rect(x + 224, y + 5, t["stack"] * scale, 26, fill, edge, 1.1)
            if used:
                f.rect(x + 224, y + 5, used * scale, 26, "none", edge, 1.1, hatch="used0" if t["core"] == "0" else "used1")
            y += row
        return y
    used = any("used" in t for t in b["tasks"])
    f.text(40, 32, "Each row: priority, task, stack to scale." + " Hatched: highest use measured on a board." * used, 17, SOFT)
    panel(40, b["core0"], left, top)
    y = panel(812, b["core1"], right, top)
    if either:
        panel(812, "Either core", either, y + 0.6 * row + 12)
    x, w, y = 464, 272, top
    f.text(x + w / 2, y - 12, "Memory used by both cores", 19, bold=True, anchor="middle")
    for s in shared:
        fill, edge, _ = GROUPS["both"]
        f.rect(x, y, w, 48, fill, edge, 1.1)
        f.text(x + w / 2, y + 20, s["name"], 16, anchor="middle")
        f.text(x + w / 2, y + 39, s["detail"] if "detail" in s else sci(s["bytes"]), 14, SOFT, anchor="middle")
        for flow, at, ends in (("0>1", 15, ((x - 34, x - 2), (x + w + 2, x + w + 34))), ("1>0", 33, ((x + w + 34, x + w + 2), (x - 2, x - 34)))):
            if s["flow"] in (flow, "both"):
                for start, end in ends:
                    f.line([(start, y + at), (end, y + at)], arrow=True)
        y += step
    f.save()


def overlap(m, b):
    o = b["overlap"]
    rows = o["cases"]
    f = Figure("overlap", 1200, 116 + 74 * len(rows) + 62, f"Temporary heap use of the {b['name']} against the free heap", b["captions"]["overlap"])
    left, right = 330, 1040
    top = o["axis"]
    px = lambda n: left + (right - left) * n / top
    y0, y1 = 116, 116 + 74 * len(rows)
    for n in range(0, top + 1, 10000 if top <= 90000 else 20000):
        f.line([(px(n), y0), (px(n), y1)], "#d9d9d9", 0.8)
        f.text(px(n), y1 + 22, f"{n // 1000}", 16, anchor="middle")
    f.text((left + right) / 2, y1 + 46, "Heap in use above the idle level (× 10^{3} B)", 17, anchor="middle")
    lo, hi = b["idle"]["low"], b["idle"]["high"]
    f.rect(px(lo), y0, px(hi) - px(lo), y1 - y0, "#ececec", "none", 0)
    f.line([(px(lo), y0 - 6), (px(lo), y1)], INK, 1.4, "7 4")
    f.line([(px(hi), y0 - 6), (px(hi), y1)], INK, 1.4, "7 4")
    label = f"{sci(lo, '', 2).strip()} to {sci(hi)}, {b['idle']['class']}"
    peak = px(b["fieldPeak"]["bytes"]) if "fieldPeak" in b else 0
    x = max(min((px(lo) + px(hi)) / 2 - width(label, 15) / 2, right + 10 - width(label, 15)), peak + 9 if peak < px(lo) else 0)
    f.text(x, y0 - 34, "Free heap at idle", 16, bold=True)
    f.text(x, y0 - 15, label, 15, SOFT)
    if "fieldPeak" in b:
        p = b["fieldPeak"]
        f.line([(px(p["bytes"]), y0 - 58), (px(p["bytes"]), y1)], "#b9501c", 1.6)
        f.text(px(p["bytes"]) - 8, y0 - 46, f"{p['label']}: {sci(p['bytes'])}", 15, anchor="end")
    f.text(f.w - 40, y0 - 15, "Sum", 16, bold=True, anchor="end")
    names = list(o["users"])
    y = y0 + 12
    seen = {}
    for case in rows:
        lines = Figure.wrap(case["name"], 17, left - 60)
        for n, line in enumerate(lines):
            f.text(left - 16, y + 18 + 19 * n - (9 if len(lines) > 1 else 0), line, 17, anchor="end")
        x = 0
        for user in case["users"]:
            u = o["users"][user]
            fill, edge, _ = GROUPS[u["group"]]
            f.rect(px(x), y, px(x + u["bytes"]) - px(x), 34, fill, edge, 1.1, hatch=u.get("hatch"))
            f.text((px(x) + px(x + u["bytes"])) / 2, y + 23, u["key"], 17, anchor="middle", bold=True, halo=bool(u.get("hatch")))
            x += u["bytes"]
            seen[user] = True
        f.text(f.w - 40, y + 23, sci(x), 17, anchor="end")
        f.text(left + 4, y + 52, case["note"], 15, SOFT, halo=True)
        y += 74
    f.lines = Figure.wrap(f.caption + " " + " ".join(f"{o['users'][n]['key']}: {o['users'][n]['label']}, {sci(o['users'][n]['bytes'])} ({o['users'][n]['class']})." for n in names if n in seen), 19, f.w - 80)
    f.h = f.body + 26 + 25 * len(f.lines)
    f.save()


def tls(b):
    t = json.loads((DATA / "tls-session.json").read_text(encoding="utf-8"))
    f = Figure("tls", 1200, 540, "Heap use of one HTTPS session", b["captions"]["tls"])
    left, right, y0, y1 = 110, 1150, 30, 480
    top = 25000
    py = lambda n: y1 - (y1 - y0) * n / top
    for n in range(0, top + 1, 5000):
        f.line([(left, py(n)), (right, py(n))], "#d9d9d9" if n else INK, 0.8 if n else 1.2)
        f.text(left - 12, py(n) + 5, f"{n // 1000}", 16, anchor="end")
    f.text(44, (y0 + y1) / 2, "TLS heap in use (× 10^{3} B)", 17, anchor="middle", rotate=-90)
    series = t["series"]
    count = len(series[0]["high"])
    px = lambda i: left + (right - left) * i / count
    for phase in t["phases"]:
        a, z = px(phase["from"] * count), px(phase["to"] * count)
        f.line([(a, y0), (a, y1 + 8)], RULE, 0.8, "3 4")
        for n, line in enumerate(phase["name"].split("|")):
            f.text((a + z) / 2, y1 + 24 + 18 * n, line, 15, anchor="middle")
    for s, (color, dash) in zip(series, ((GROUPS["core0"][1], ""), (GROUPS["core1"][1], ""))):
        upper = [(px(i + k), py(v)) for i, v in enumerate(s["high"]) for k in (0, 1)]
        lower = [(px(i + k), py(v)) for i, v in reversed(list(enumerate(s["low"]))) for k in (1, 0)]
        f.parts.append(f'<polygon points="{" ".join(f"{x:.1f},{y:.1f}" for x, y in upper + lower)}" fill="{color}" fill-opacity="0.28"/>')
        f.line(upper, color, 1.5, dash)
        i = max(range(count), key=lambda i: s["high"][i])
        side = 1 if i < count / 2 else -1
        f.line([(px(i + .5), py(s["high"][i]) - 4), (px(i + .5) + 26 * side, py(s["high"][i]) - 20)], color, 1)
        f.text(px(i + .5) + 30 * side, py(s["high"][i]) - 20, f"{s['name']}: peak {sci(s['peak'])}", 16, anchor="start" if side > 0 else "end", halo=True)
    f.save()


TEXT = {
    "en": {"file": "docs/MEMORY.md", "head": ("Block", "Bytes", "Core", "Used for", "Source of the number"),
           "area": ("Area", "Bytes", "Notes"),
           "areas": ("Program code in RAM", "Static data", "Heap area 1, main RAM", "Heap area 2, reused boot ROM area",
                     "Heap area 3, separate SRAM", "Heap area 4, RTC fast RAM", "RTC slow RAM, in use", "Caches"),
           "notes": ("code that must run while flash is busy", "`.data` and `.bss`", "largest area", "", "", "no DMA", None,
                     "16 KiB instructions, 32 KiB data"),
           "core": {"core0": "0", "core1": "1", "both": "0 and 1", "sdk": "SDK"},
           "evidence": {"elf": "linked firmware", "source": "source code", "field": "field", "bench": "bench board",
                        "host": "computer", "estimate": "estimate", "calculated": "calculated"}},
    "id": {"file": "docs/id/MEMORY.md", "head": ("Blok", "Byte", "Core", "Dipakai untuk", "Asal angka"),
           "area": ("Area", "Byte", "Catatan"),
           "areas": ("Kode program di RAM", "Data statis", "Area heap 1, RAM utama", "Area heap 2, bekas area boot ROM",
                     "Area heap 3, SRAM terpisah", "Area heap 4, RAM cepat RTC", "RAM lambat RTC, terpakai", "Cache"),
           "notes": ("kode yang harus tetap jalan saat flash sibuk", "`.data` dan `.bss`", "area terbesar", "", "", "tanpa DMA", None,
                     "16 KiB instruksi, 32 KiB data"),
           "core": {"core0": "0", "core1": "1", "both": "0 dan 1", "sdk": "SDK"},
           "evidence": {"elf": "firmware hasil link", "source": "kode sumber", "field": "lapangan", "bench": "board uji",
                        "host": "komputer", "estimate": "perkiraan", "calculated": "hitungan"}},
}


def tables(m, b):
    """Fill <!-- memory:NAME --> ... <!-- /memory --> in both languages."""
    size = lambda item: item.get("bytes") or item["stack"]
    number = lambda n: f"{n:,}".replace(",", "\u202f")

    def table(name, t):
        if name == "areas":
            sizes = (m["code"], m["data"] + m["bss"], *m["heap"], m["rtcSlowStatic"], 48 * KIB)
            head, rows = t["area"], [(a, number(n), b["rtcSlow"][t["lang"]] if note is None else note) for a, n, note in zip(t["areas"], sizes, t["notes"])]
        else:
            head, rows = t["head"], []
            for i in sorted(b[name], key=lambda i: -size(i)):
                core = i["core"].replace("any", t["core"]["both"]) if "core" in i else t["core"][i["group"]]
                rows.append((i["name"], number(size(i)), core, i["use"][t["lang"]], t["evidence"][i["evidence"]]))
        rule = "|".join(" ---: " if n == 1 else " --- " for n in range(len(head)))
        return "\n".join(["| " + " | ".join(head) + " |", f"|{rule}|", *("| " + " | ".join(row) + " |" for row in rows)])

    for lang, t in TEXT.items():
        path = ROOT / t["file"]
        if path.exists():
            old = path.read_text(encoding="utf-8")
            new = re.sub(r"(<!-- memory:(\w+) -->\n).*?(<!-- /memory -->)",
                         lambda k: f"{k[1]}\n{table(k[2], dict(t, lang=lang))}\n\n{k[3]}", old, flags=re.S)
            if new != old:
                path.write_text(new, encoding="utf-8", newline="\n")


def main():
    b = json.loads((DATA / "budget.json").read_text(encoding="utf-8"))
    if len(sys.argv) == 4 and sys.argv[1] in ("measure", "check"):
        now = measure(sys.argv[2], sys.argv[3], [n for i in b["static"] + b["queues"] + b["shared"] for n in i.get("symbols", ())])
        path = DATA / "measured.json"
        if sys.argv[1] == "measure":
            path.write_text(json.dumps(now, indent=1) + "\n", encoding="utf-8", newline="\n")
            print(json.dumps(now, indent=1))
            return
        old = json.loads(path.read_text(encoding="utf-8"))
        drift = {k: (old[k], now[k]) for k in ("code", "data", "bss") if abs(old[k] - now[k]) > 4096}
        drift.update({k: (old["symbols"].get(k), n) for k, n in now["symbols"].items() if abs(old["symbols"].get(k, 0) - n) > 256})
        if drift:
            sys.exit(f"docs/memory/measured.json is out of date (file, build): {drift}")
        print("Memory documentation matches the build")
        return
    for item in b["tasks"] + b["queues"] + b["heap"] + b["static"] + b.get("optional", []) + list(b["overlap"]["users"].values()):
        if "check" in item and item["check"][1] not in (ROOT / item["check"][0]).read_text(encoding="utf-8"):
            sys.exit(f"docs/memory/budget.json: '{item['check'][1]}' is no longer in {item['check'][0]}")
    m = json.loads((DATA / "measured.json").read_text(encoding="utf-8"))
    for item in b["static"] + b["queues"] + b["shared"]:
        if "symbols" in item:  # a queue holds copies of an object that also exists as static data
            item["bytes"] = item.get("slots", 1) * sum(m["symbols"][n] for n in item["symbols"])
    address_map(m, b)
    blocks(m, b)
    cores(m, b)
    overlap(m, b)
    tls(b)
    tables(m, b)


if __name__ == "__main__":
    main()
