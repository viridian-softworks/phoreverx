"""Font trial: the make_art.py concepts with the wordmark and icon P set in a given font, as outlines.
Usage: make_fonts.py <out dir> <name>=<font file> ...   (fonts stay in private/, only outlines are written)"""
import pathlib, sys
from fontTools.ttLib import TTFont
from fontTools.pens.svgPathPen import SVGPathPen
from fontTools.pens.transformPen import TransformPen

here = pathlib.Path(__file__).parent
src = (here / "make_art.py").read_text(encoding="utf-8")
defs_part, build_part = src.split("# ── icon", 1)
build_part = "# ── icon" + build_part
out_root = pathlib.Path(sys.argv[1])

def load(font_file):
    f = TTFont(font_file)
    gs, cmap = f.getGlyphSet(), f.getBestCmap()
    os2 = f["OS/2"]
    cap = getattr(os2, "sCapHeight", 0) or 0
    if not cap:                                     # measure H
        from fontTools.pens.boundsPen import BoundsPen
        bp = BoundsPen(gs); gs[cmap[ord("H")]].draw(bp); cap = bp.bounds[3]
    return gs, cmap, 100.0 / cap

for spec in sys.argv[2:]:
    name, font_file = spec.split("=", 1)
    gs, cmap, k = load(font_file)
    ns = {"__name__": "art", "sys": sys}
    sys.argv[1] = str(out_root / name)              # make_art.py writes to argv[1]
    exec(compile(defs_part, "make_art.py", "exec"), ns)

    def glyph(ch, x):
        g = gs[cmap[ord(ch)]]
        pen = SVGPathPen(gs); g.draw(TransformPen(pen, (k, 0, 0, -k, x, 100)))   # outlines in cap-100 space, so gradients fit
        return f'<path d="{pen.getCommands()}"/>', g.width * k

    def letters(text, gap=0):
        x, parts, placed = 0.0, [], []
        for ch in text:
            p, w = glyph(ch, x); parts.append(p); placed.append((ch, x, w)); x += w + 4
        return "".join(parts), x - 4, placed

    def styled(paths, fill, glow, outline="#0a2556", glow_op=.75):
        return (f'<g fill="{glow}" stroke="{glow}" stroke-width="16" stroke-linejoin="round" opacity="{glow_op}" filter="url(#backglow)">{paths}</g>'
                f'<g fill="{outline}" stroke="{outline}" stroke-width="7" stroke-linejoin="round">{paths}</g>'
                f'<g fill="url(#{fill})">{paths}</g>')

    pp, pw, _ = letters("P")
    ns["letters"], ns["styled"] = letters, styled
    # the icon's mark: the P with a small green X set low beside it, like a subscript
    xp, xw, _ = letters("X")
    xs, xgap = .58, 4
    XSUB = (f'<g transform="translate({pw + xgap:.1f} {100 - 100*xs + 18:.1f}) scale({xs})">'
            f'{styled(xp, "green", "#7dff5a", outline="#0b3a12", glow_op=.9)}</g>')
    ns["GLYPHS"] = dict(ns["GLYPHS"], P=(pw + xgap + xw * xs, None))
    # the icon builds its P from GLYPHS["P"]'s path; give it the font's outline instead
    bp = build_part.replace('styled(f"<path d=\\"{pd}\\"/>", "soft", "#bff0ff", glow_op=.9)',
                            '(styled(PPATH, "soft", "#bff0ff", glow_op=.9) + XSUB)').replace("k = 3.1", "k = 2.7")
    ns["PPATH"], ns["XSUB"] = pp, XSUB
    exec(compile(bp, "make_art.py", "exec"), ns)

    # Taglines: replace the <text> elements make_art.py writes with this font's outlines.
    import html, re
    def tagline(m):
        a = dict(re.findall(r'([\w-]+)="([^"]*)"', m.group(1)))
        text = html.unescape(m.group(2))
        size, track = float(a["font-size"]), float(a.get("letter-spacing", 0))
        f = 0.7 * size / 100                        # cap height ~ 0.7 em
        x, parts = 0.0, []
        for ch in text:
            if ch == " " or ord(ch) not in cmap:
                x += 30 + track / f; continue
            p, w = glyph(ch, x); parts.append(p); x += w + track / f
        x -= track / f
        cx, base = float(a["x"]), float(a["y"])
        sw = float(a.get("stroke-width", 0)) / f
        return (f'<g transform="translate({cx - x*f/2:.1f} {base - 100*f:.1f}) scale({f:.4f})" fill="{a["fill"]}" '
                f'stroke="{a.get("stroke", "none")}" stroke-width="{sw:.1f}" stroke-linejoin="round" paint-order="stroke">{"".join(parts)}</g>')
    for svg in (out_root / name).glob("*.svg"):
        s = svg.read_text(encoding="utf-8")
        svg.write_text(re.sub(r"<text ([^>]*)>([^<]*)</text>", tagline, s), encoding="utf-8")
