#!/usr/bin/env python3
"""Render a remote layout (docs/LAYOUT.md) to a PNG, using the same fonts and rules as the panel.

  python3 tools/preview_layout.py layout.json preview.png
  python3 tools/preview_layout.py response.yaml preview.png   # copied from HA Developer tools > Actions

Accepts a plain layout, a Home Assistant state object (layout in "attributes") or a script's
reply (layout in "service_response").
Needs Pillow. Run tools/makefont.py first if include/fonts/ is missing.
"""
import json
import pathlib
import re
import sys

from PIL import Image, ImageDraw

ROOT = pathlib.Path(__file__).resolve().parent.parent
W, H = 800, 480
FONTS = {  # name -> (header, smaller)
    "digits150": ("NotoSansBold150Digits", "bold46"),
    "bold46": ("NotoSansBold46", "bold34"),
    "bold34": ("NotoSansBold34", "bold24"),
    "bold24": ("NotoSansBold24", "medium18"),
    "medium24": ("NotoSansMedium24", "medium18"),
    "medium18": ("NotoSansMedium18", None),
}
_cache = {}


def load_font(name):
    """Parse an Adafruit-GFX header from include/fonts into (first, glyphs, bitmap)."""
    header = FONTS.get(name, FONTS["medium24"])[0]
    if header not in _cache:
        src = (ROOT / "include" / "fonts" / f"{header}.h").read_text()
        bitmap = bytes(int(b, 16) for b in re.findall(r"0x([0-9A-F]{2})", src.split("Glyphs[]")[0].split("Bitmaps[]")[1]))
        glyphs = [tuple(map(int, g)) for g in re.findall(r"\{\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+),\s*(-?\d+),\s*(-?\d+)\}", src)]
        first = int(re.search(r"Glyphs, 0x([0-9A-F]+), 0x", src).group(1), 16)
        _cache[header] = (first, glyphs, bitmap)
    return _cache[header]


def font_text(s):
    """Same mapping as the firmware: Latin-1 characters keep their byte, others become '?'."""
    return "".join(c if ord(c) < 0x100 else "?" for c in str(s))


def width(s, name):
    first, glyphs, _ = load_font(name)
    return sum(glyphs[ord(c) - first][3] for c in s if 0 <= ord(c) - first < len(glyphs))


def draw_text(img, s, x, y, name, align, color):
    first, glyphs, bitmap = load_font(name)
    w = width(s, name)
    x = x if align == "left" else x - w // 2 if align == "center" else x - w
    px = img.load()
    for c in s:
        i = ord(c) - first
        if not 0 <= i < len(glyphs):
            continue
        off, gw, gh, adv, xo, yo = glyphs[i]
        bit = 0
        for yy in range(gh):
            for xx in range(gw):
                if bitmap[off + bit // 8] & (0x80 >> (bit % 8)):
                    X, Y = x + xo + xx, y + yo + yy
                    if 0 <= X < W and 0 <= Y < H:
                        px[X, Y] = color
                bit += 1
        x += adv


def render(layout):
    for key in ("service_response", "attributes"):  # Home Assistant script reply / state object
        if isinstance(layout.get(key), dict):
            layout = layout[key]
            break
    root = layout
    ink = lambda v, d=0: 255 if v == "white" else 0 if v == "black" else d
    img = Image.new("L", (W, H), ink(root.get("background"), 255))
    d = ImageDraw.Draw(img)
    for e in root.get("elements", []):
        t, c = e.get("type"), ink(e.get("color"), 0)
        x, y, w, h, sw = e.get("x", 0), e.get("y", 0), e.get("w", 0), e.get("h", 0), max(1, e.get("width", 1))
        if t == "text":
            name, s, fit = e.get("font", "medium24"), font_text(e.get("text", "")), e.get("fit", 0)
            name = name if name in FONTS else "medium24"
            while fit and FONTS[name][1] and width(s, name) > fit:
                name = FONTS[name][1]
            draw_text(img, s, x, y, name, e.get("align", "left"), c)
        elif t == "rect":
            box, r = [x, y, x + w - 1, y + h - 1], e.get("radius", 0)
            if e.get("fill"):
                d.rounded_rectangle(box, r, fill=c) if r else d.rectangle(box, fill=c)
            else:
                d.rounded_rectangle(box, r, outline=c, width=sw) if r else d.rectangle(box, outline=c, width=sw)
        elif t == "line":
            d.line([x, y, e.get("x2", x), e.get("y2", y)], fill=c, width=sw)
        elif t == "circle":
            r = e.get("r", 0)
            d.ellipse([x - r, y - r, x + r, y + r], fill=c if e.get("fill") else None,
                      outline=None if e.get("fill") else c, width=sw)
        else:
            print(f"unknown element type {t!r} skipped", file=sys.stderr)
    return img.point(lambda v: 255 if v >= 128 else 0).convert("1")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src = pathlib.Path(sys.argv[1]).read_text()
    try:
        layout = json.loads(src)
    except json.JSONDecodeError:  # Home Assistant shows action responses as YAML
        import yaml
        layout = yaml.safe_load(src)
    render(layout).save(sys.argv[2])
    print("wrote", sys.argv[2])
