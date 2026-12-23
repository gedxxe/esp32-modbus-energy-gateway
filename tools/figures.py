"""Drawing library for every figure of the documents, in the style of an IEEE paper.

Times text, white background, thin black lines and one fixed set of soft colours. A
figure is a function that fills a Figure and calls save(). The number in the caption is
the position of the figure in README.md, docs/MANUAL.md and docs/REFERENCE.md, so nobody
writes a number by hand. save() stops when a text leaves its box or the canvas, or when
it covers another text or a line.
This file is the same in the Client and the Gateway repository.
"""
import html, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "docs/assets"
READING_ORDER = ("README.md", "docs/MANUAL.md", "docs/REFERENCE.md")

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
    """Canvas of w pixels (1200 for the full page, 700 for one column) and h pixels above the caption."""

    def __init__(self, name, w, h, title, caption):
        self.name, self.w, self.title, self.parts = name, w, title, []
        self.texts, self.segments = [], []
        self.caption, self.body = f"Fig. {number(name)}. {caption}", h
        self.lines = self.wrap(self.caption, 19, w - 80)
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
        self.segments += zip(points, points[1:])
        self.parts.append(f'<polyline points="{" ".join(f"{x:.1f},{y:.1f}" for x, y in points)}" fill="none" stroke="{color}" stroke-width="{lw}"{d}{a}/>')

    def text(self, x, y, s, size=17, color=INK, bold=False, anchor="start", rotate=None, halo=False):
        if rotate is None:
            left = x - width(s, size, bold) * {"start": 0, "middle": 0.5, "end": 1}[anchor]
            self.texts.append((left, y - 0.7 * size, left + width(s, size, bold), y + 0.2 * size, s, halo))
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

    def box(self, x, y, w, h, lines, group=None, size=17, bold=False, dash="", hatch=None, anchor="middle"):
        """Rectangle with its text. With bold=True the first line is a name and the others are smaller."""
        fill, edge = GROUPS[group][:2] if group else (PAPER, INK)
        self.rect(x, y, w, h, fill, edge, 1.1, dash, hatch)
        lines = [lines] if isinstance(lines, str) else lines
        top = y + h / 2 - (len(lines) - 1) * (size + 3) / 2 + 0.33 * size
        for n, line in enumerate(lines):
            name = bold and n == 0
            now = size if name or not bold else size - 2
            if width(line, now, name) > w - 10 or len(lines) * (size + 3) > h:
                raise ValueError(f"{self.name}: '{line}' does not fit in a box of {w} x {h}")
            self.text(x + (w / 2 if anchor == "middle" else 9), top + n * (size + 3), line, now, SOFT if bold and n else INK, name, anchor, halo=bool(hatch))

    def diamond(self, cx, cy, w, h, lines, size=16):
        """Decision. The answers stand on the arrows that leave it."""
        lines = [lines] if isinstance(lines, str) else lines
        corners = ((cx - w / 2, cy), (cx, cy - h / 2), (cx + w / 2, cy), (cx, cy + h / 2))
        self.parts.append(f'<polygon points="{" ".join(f"{x:.1f},{y:.1f}" for x, y in corners)}" fill="{PAPER}" stroke="{INK}" stroke-width="1.1"/>')
        for n, line in enumerate(lines):
            y = cy + (n - (len(lines) - 1) / 2) * (size + 3)
            if width(line, size) > w * (1 - 2 * (abs(y - cy) + size / 2) / h):
                raise ValueError(f"{self.name}: '{line}' does not fit in the diamond")
            self.text(cx, y + 0.33 * size, line, size, anchor="middle")

    def zone(self, x, y, w, h, title):
        """Dashed frame around the parts of one device, one core or one site."""
        self.rect(x, y, w, h, "none", RULE, 1.1, "2 3")
        self.segments += [((x, y), (x + w, y)), ((x, y + h), (x + w, y + h)), ((x, y), (x, y + h)), ((x + w, y), (x + w, y + h))]
        self.text(x + w / 2, y + 22, title, 17, bold=True, anchor="middle")

    def arrow(self, points, label="", at=None, color=INK, dash="", both=False, anchor="middle", size=15):
        """Line with a head at its last point. The label stands above the middle, or at the given point; "|" starts a new line."""
        self.line(points, color, 1.2, dash, arrow=True)
        if both:
            self.line(points[1::-1], color, 1.2, dash, arrow=True)
        if label:
            (x0, y0), (x1, y1) = points[0], points[-1]
            x, y = at or ((x0 + x1) / 2, (y0 + y1) / 2 - 7)
            for n, line in enumerate(label.split("|")):
                self.text(x, y + n * (size + 3), line, size, anchor=anchor)

    def check(self):
        for n, (x0, y0, x1, y1, s, halo) in enumerate(self.texts):
            if x0 < 4 or y0 < 0 or x1 > self.w - 4 or y1 > self.body:
                raise ValueError(f"{self.name}: '{s}' leaves the canvas")
            for a0, b0, a1, b1, other, _ in self.texts[:n]:
                if min(x1, a1) - max(x0, a0) > 1 and min(y1, b1) - max(y0, b0) > 1:
                    raise ValueError(f"{self.name}: '{s}' covers '{other}'")
            for (px, py), (qx, qy) in () if halo else self.segments:
                straight = px == qx or py == qy
                if straight and min(px, qx) < x1 - 1 and max(px, qx) > x0 + 1 and min(py, qy) < y1 - 1 and max(py, qy) > y0 + 1:
                    raise ValueError(f"{self.name}: a line crosses '{s}'")

    def save(self):
        self.check()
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
        write(OUT / f"{self.name}.svg", svg)


# --- numbers and files ------------------------------------------------------

PICTURE = r"\]\((?:\.\./)*(?:docs/)?assets/([\w-]+)\.svg\)"


def numbers():
    """Name of every figure in reading order, with its number."""
    found = {}
    for file in READING_ORDER:
        for name in re.findall(r"!\[[^\]]*" + PICTURE, (ROOT / file).read_text(encoding="utf-8")):
            if name != "midea-logo":
                found.setdefault(name, len(found) + 1)
    return found


def number(name):
    if name not in numbers():
        sys.exit(f"docs/assets/{name}.svg is in no document: show it or remove its drawing")
    return numbers()[name]


def number_texts():
    """Set the numbers in '![Fig. 0. Text](assets/NAME.svg)' and '[Fig. 0](#fig-NAME)'."""
    order = numbers()
    for path in (ROOT / "README.md", *sorted((ROOT / "docs").glob("*.md"))):
        text = path.read_text(encoding="utf-8")
        text = re.sub(r"!\[(Fig\.|Gambar) \d+([^\]]*)" + PICTURE, lambda m: f"![{m[1]} {order[m[3]]}{m[2]}" + m[0][m.end(2) - m.start():], text)
        text = re.sub(r"\[(Fig\.|Gambar) \d+\](\([^)#\s]*#fig-([\w-]+)\))", lambda m: f"[{m[1]} {order[m[3]]}]{m[2]}", text)
        write(path, text)


def write(path, content):
    """Save a generated file. With --check on the command line: stop when it would change."""
    if path.exists() and path.read_text(encoding="utf-8") == content:
        return
    if "--check" in sys.argv:
        sys.exit(f"{path.relative_to(ROOT).as_posix()} is out of date: run python tools/generate_docs.py")
    path.write_text(content, encoding="utf-8", newline="\n")
