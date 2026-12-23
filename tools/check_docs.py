#!/usr/bin/env python3
"""Check the documents: allowed files, links, anchors, figures, versions, generated parts.

    python tools/check_docs.py

Prints every problem and ends with exit code 1 when there is one. Standard library only.
"""
import os
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from fnmatch import fnmatchcase
from pathlib import Path
from urllib.parse import unquote, urlsplit

ROOT = Path(__file__).resolve().parent.parent
# Every document has one place. A new fact goes into one of these files.
REQUIRED = ("README.md", "CHANGELOG.md", "AGENTS.md", "docs/MANUAL.md", "docs/REFERENCE.md",
            "docs/engineering/WEBSITE_CONTRACT_V0_2_0.md", "agentic/decisions.md", "agentic/operations.md",
            "agentic/guardrails.md", "agentic/current-state.md")
ALLOWED = (*REQUIRED, "agentic/*.md", "firmware/lib/AdaptiveLoRa/PROVENANCE.md", "firmware/lib/StationContract/PROVENANCE.md")
CODE = (".py", ".h", ".cpp", ".inc", ".ini", ".csv", ".jsx", ".js", ".mjs", ".yml", ".html")
ELSEWHERE = {"tools/secure_provision.py"}  # in the Adaptive-LoRa repository
errors = []


def need(ok, message):
    if not ok:
        errors.append(message)


def git_files(*options):
    out = subprocess.check_output(["git", "ls-files", "-z", *options], cwd=ROOT)
    return sorted({name for name in out.decode("utf-8").split("\0") if name})


def exact_case(path):
    """The path exists with this spelling. Windows would also accept another one."""
    current = ROOT
    for part in path.relative_to(ROOT).parts:
        if not current.is_dir() or part not in {p.name for p in current.iterdir()}:
            return False
        current = current / part
    return True


def read(path):
    """A few old files have bytes that are not UTF-8."""
    return path.read_text(encoding="utf-8", errors="replace")


def prose(text):
    """Text without code, which can contain something that looks like a link."""
    return re.sub(r"`[^`\n]*`", "", re.sub(r"^( *)```.*?^ *```\s*?$", "", text, flags=re.M | re.S))


def anchors(path):
    """Anchors as GitHub makes them from headings, and explicit ones."""
    text = re.sub(r"^( *)```.*?^ *```\s*?$", "", read(path), flags=re.M | re.S)
    found, seen = set(re.findall(r'<a (?:id|name)="([^"\s]+)"', text)), {}
    for heading in re.findall(r"^#{1,6}\s+(.+?)\s*#*$", text, re.M):
        heading = re.sub(r"!?\[([^\]]*)\]\([^)]*\)|<[^>]+>", lambda m: m[1] or "", heading)
        slug = re.sub(r"[^\w\- ]", "", heading.lower()).replace(" ", "-")
        found.add(f"{slug}-{seen[slug]}" if slug in seen else slug)
        seen[slug] = seen.get(slug, 0) + 1
    return found


def check_target(source, target):
    """A link inside the repository. True when it is one."""
    parsed = urlsplit(target)
    if parsed.scheme or parsed.netloc:
        return False
    name = source.relative_to(ROOT).as_posix()
    # Not resolve(): on Windows it would correct a wrong spelling.
    path = Path(os.path.normpath(source.parent / unquote(parsed.path))) if parsed.path else source
    if not path.is_relative_to(ROOT):
        errors.append(f"{name}: link leaves the repository: {target}")
    elif not path.exists() or not exact_case(path):
        errors.append(f"{name}: link to a missing file or another spelling: {target}")
    elif parsed.fragment and path.suffix == ".md":
        need(unquote(parsed.fragment) in anchors(path), f"{name}: missing anchor {target}")
    return True


def check_files(markdown):
    for name in markdown:
        need(any(fnmatchcase(name, pattern) for pattern in ALLOWED),
             f"{name}: not an allowed document. Move its facts into the manual, the reference or agentic/")
    for name in REQUIRED:
        need(name in markdown, f"{name}: missing")


def check_links(markdown):
    count = 0
    for name in markdown:
        path = ROOT / name
        text = prose(read(path))
        targets = re.findall(r"\]\(\s*(<[^>]+>|[^)\s]+)(?:\s+[\"'][^)]*)?\)", text)
        targets += re.findall(r"^\s*\[[^\]]+\]:\s*(\S+)", text, re.M)
        targets += re.findall(r'(?:src|href)="([^"]+)"', text)
        count += sum(check_target(path, target.strip("<>")) for target in targets)
        for figure in re.findall(r"!\[[^\]]*\]\([^)]*assets/([\w-]+)\.svg\)", text):
            need(f'<a id="fig-{figure}"></a>' in text, f'{name}: the figure {figure} has no <a id="fig-{figure}"></a>')
    return count


def check_code(files):
    """Documents that comments, scripts and workflows name."""
    for name in files:
        if not name.endswith(CODE) or name.startswith("firmware/lib/") or name == "firmware/include/web/assets.h":
            continue
        text = read(ROOT / name)
        for file, anchor in re.findall(r"(?<![\w/.-])((?:docs|agentic)/[\w/.-]+\.md)(?:#([\w-]+))?", text):
            if file.startswith("docs/en/"):  # the Adaptive-LoRa repository
                continue
            path = ROOT / file
            need(path.is_file(), f"{name}: names the missing document {file}")
            if anchor and path.is_file():
                need(anchor in anchors(path), f"{name}: names the missing anchor {file}#{anchor}")


def check_names(markdown):
    """Images and repository paths that the documents name."""
    ini = read(ROOT / "firmware/platformio.ini")
    for name in markdown:
        if name.startswith(("firmware/lib/", "docs/engineering/")) or name == "CHANGELOG.md":
            continue
        text = read(ROOT / name)
        for environment in sorted(set(re.findall(r"\bheltec_v3\w*", text))):
            need(f"[env:{environment}]" in ini, f"{name}: unknown image {environment}")
        paths = re.findall(r"`((?:agentic|dashboard|docs|firmware|flasher|tests|tools|\.github)/[\w./-]*)`", text)
        for file in sorted({*paths, *re.findall(r"(?<![\w./-])tools/\w+\.\w+", text)} - ELSEWHERE):
            need((ROOT / file).exists() and exact_case(ROOT / file), f"{name}: names the missing path {file}")


def check_svgs(tracked):
    files = sorted((ROOT / "docs/assets").rglob("*.svg"))
    for path in files:
        name = path.relative_to(ROOT).as_posix()
        need(name in tracked, f"{name}: not in Git")
        text = path.read_text(encoding="utf-8")
        need("<!" not in text and "<?" not in text, f"{name}: declaration or processing instruction")
        try:
            root = ET.fromstring(text)
        except ET.ParseError as error:
            errors.append(f"{name}: not well-formed: {error}")
            continue
        need(root.tag == "{http://www.w3.org/2000/svg}svg" and root.get("viewBox"), f"{name}: no SVG root with a viewBox")
        for element in root.iter():
            tag = element.tag.rsplit("}", 1)[-1]
            need(tag not in ("script", "foreignObject", "style", "image", "iframe"), f"{name}: element {tag} is not allowed")
            for key, value in element.attrib.items():
                key = key.rsplit("}", 1)[-1].lower()
                need(not key.startswith("on"), f"{name}: event handler {key}")
                need(key != "href" or value.startswith("#"), f"{name}: external link {value}")
                need(not re.search(r"url\(\s*['\"]?(?!#)", value), f"{name}: external resource in {key}")
    return len(files)


def check_versions():
    """Versions in the README against the pins of the build."""
    ini = (ROOT / "firmware/platformio.ini").read_text(encoding="utf-8")
    readme = (ROOT / "README.md").read_text(encoding="utf-8")
    pins = {"pioarduino": re.search(r"^platform = \S+/download/([\d.]+)/", ini, re.M)[1]}
    pins.update((library.split("/")[-1], version) for library, version in re.findall(r"^\s+(\w+/[^@\n]+)@([\d.]+)\s*$", ini, re.M))
    for name in ("pioarduino", "RadioLib", "ArduinoJson"):
        need(re.search(rf"(?<![\d.]){re.escape(pins[name])}(?![\d.]*\d)", readme), f"README.md: {name} {pins[name]} is missing")
    for name, version in pins.items():
        for named in re.findall(rf"(?<!/ ){re.escape(name)}[\s`*|@]*v?(\d+(?:\.\d+)+)", readme):
            need(named == version, f"README.md: {name} {named}, but firmware/platformio.ini pins {version}")


def main():
    tracked = git_files()
    files = [name for name in sorted({*tracked, *git_files("--others", "--exclude-standard")}) if (ROOT / name).is_file()]
    markdown = [name for name in files if name.lower().endswith(".md")]
    check_files(markdown)
    links = check_links(markdown)
    check_code(files)
    check_names(markdown)
    svgs = check_svgs(tracked)
    check_versions()
    generated = subprocess.run([sys.executable, str(ROOT / "tools/generate_docs.py"), "--check"], capture_output=True, text=True)
    need(generated.returncode == 0, (generated.stderr or generated.stdout).strip())
    if errors:
        print("\n".join(f"FAIL: {error}" for error in errors))
        return 1
    print(f"PASS: {len(markdown)} documents, {links} local links, {svgs} figures, versions and generated parts")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
