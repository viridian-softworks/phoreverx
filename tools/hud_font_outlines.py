"""Writes src/hud_font_outlines.h: the ASCII outlines of Roboto Mono Bold, for src/hud_font.c.

    python tools/hud_font_outlines.py

Reads the font from the RmlUi submodule. The output is committed, so only a change of font needs this.
"""
import os
import struct

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
FONT = os.path.join(ROOT, "extern", "RmlUi", "Samples", "assets", "RobotoMono-Bold.ttf")
OUT = os.path.join(ROOT, "src", "hud_font_outlines.h")

d = open(FONT, "rb").read()
tables = {d[12 + i * 16:16 + i * 16].decode(): struct.unpack_from(">I", d, 20 + i * 16)[0]
          for i in range(struct.unpack_from(">H", d, 4)[0])}
long_loca = struct.unpack_from(">h", d, tables["head"] + 50)[0]


def glyph_index(c):
    cmap = tables["cmap"]
    for i in range(struct.unpack_from(">H", d, cmap + 2)[0]):
        s = cmap + struct.unpack_from(">I", d, cmap + 8 + i * 8)[0]
        if struct.unpack_from(">H", d, s)[0] == 4:
            break
    else:
        raise SystemExit("no format 4 cmap")
    n = struct.unpack_from(">H", d, s + 6)[0] // 2
    for i in range(n):
        end, = struct.unpack_from(">H", d, s + 14 + i * 2)
        start, = struct.unpack_from(">H", d, s + 16 + n * 2 + i * 2)
        delta, = struct.unpack_from(">H", d, s + 16 + n * 4 + i * 2)
        at = s + 16 + n * 6 + i * 2
        offset, = struct.unpack_from(">H", d, at)
        if start <= c <= end:
            if not offset:
                return (c + delta) & 0xFFFF
            g, = struct.unpack_from(">H", d, at + offset + (c - start) * 2)
            return (g + delta) & 0xFFFF if g else 0
    return 0


def contours(g):
    """[(x, y, on the curve)] for each contour, in font units."""
    if long_loca:
        a, b = struct.unpack_from(">II", d, tables["loca"] + g * 4)
    else:
        a, b = (v * 2 for v in struct.unpack_from(">HH", d, tables["loca"] + g * 2))
    if a == b:
        return []
    p = tables["glyf"] + a
    n, = struct.unpack_from(">h", d, p)
    p += 10
    if n < 0:                                       # made of other glyphs
        out = []
        while True:
            flags, sub = struct.unpack_from(">HH", d, p)
            if not flags & 2 or flags & 0xC8:
                raise SystemExit("a composite glyph with scaling or point matching")
            dx, dy = struct.unpack_from(">hh" if flags & 1 else ">bb", d, p + 4)
            out += [[(x + dx, y + dy, on) for x, y, on in c] for c in contours(sub)]
            p += 8 if flags & 1 else 6
            if not flags & 0x20:
                return out
    ends = struct.unpack_from(f">{n}H", d, p)
    p += n * 2
    p += 2 + struct.unpack_from(">H", d, p)[0]      # hinting
    flags = []
    while len(flags) <= ends[-1]:
        f = d[p]
        p += 1
        flags.append(f)
        if f & 8:
            flags += [f] * d[p]
            p += 1
    axes = []
    for short, same in ((2, 16), (4, 32)):
        v, axis = 0, []
        for f in flags:
            if f & short:
                v += d[p] if f & same else -d[p]
                p += 1
            elif not f & same:
                v += struct.unpack_from(">h", d, p)[0]
                p += 2
            axis.append(v)
        axes.append(axis)
    points = [(x, y, f & 1) for x, y, f in zip(*axes, flags)]
    return [points[s:e + 1] for s, e in zip((0,) + tuple(e + 1 for e in ends), ends)]


def quads(contour):
    """The contour as start, then (control, end) pairs; a line has its middle as the control."""
    pts = []
    for i, (x, y, on) in enumerate(contour):
        px, py, pon = contour[i - 1]
        if on == pon:                               # a line's control, or the point between two controls
            pts.append(((px + x) / 2, (py + y) / 2, not on))
        pts.append((x, y, on))
    while not pts[0][2]:
        pts.append(pts.pop(0))
    return [(round(x), round(y)) for x, y, _ in pts]


def shape(c):
    """The letter's contours. i and l lose their wide serifs, as the game gives them half a letter's room."""
    out = contours(glyph_index(ord(c)))
    if c not in "il":
        return out
    body = min(out, key=lambda k: min(y for _, y, _ in k))
    dot = [k for k in out if k is not body]
    n = contours(glyph_index(ord("n")))[0]
    foot = sorted({x for x, y, _ in n if y == 0})   # the left stem of n is the first two
    half = (foot[1] - foot[0]) / 2
    middle = sum(f(x for x, _, _ in (dot or [body])[0]) for f in (min, max)) / 2
    top = max(y for _, y, _ in body)
    a, b = round(middle - half), round(middle + half)
    return dot + [[(a, 0, 1), (a, top, 1), (b, top, 1), (b, 0, 1)]]


data, first = [], []
for c in range(33, 127):
    first.append(len(data))
    for contour in shape(chr(c)):
        q = quads(contour)
        assert len(q) % 2 == 0
        data.append(len(q))
        for xy in q:
            data += xy
first.append(len(data))
cap = max(y for c in contours(glyph_index(ord("H"))) for _, y, _ in c)


def rows(values):
    line = "   "
    for v in values:
        if len(line) + len(str(v)) > 116:
            yield line
            line = "   "
        line += f" {v},"
    yield line


with open(OUT, "w", newline="\n") as f:
    f.write("""/* Made by tools/hud_font_outlines.py: the outlines of Roboto Mono Bold, ! to ~.
 * Copyright 2015 The Roboto Mono Project Authors. SIL Open Font License 1.1, as is this file:
 * extern/RmlUi/Samples/assets/LICENSE.txt.
 *
 * Each contour is its number of points, then x, y for each: on the curve and its control by turns, closed. */
""")
    f.write(f"#define HUD_FONT_CAP {cap}      /* the height of a capital */\n")
    f.write("static const uint16_t s_outline_first[95] = {\n" + "\n".join(rows(first)) + "\n};\n")
    f.write("static const int16_t s_outlines[] = {\n" + "\n".join(rows(data)) + "\n};\n")
print(len(data), "values, cap", cap)
