"""Concept art for PhoreverX: icon, logo, banner. Y2K / late-90s console look, all original.
The lettering is drawn here as stroked centrelines (wide, rounded-square sci-fi letters), not a font."""
import math, random, sys, pathlib

out = pathlib.Path(sys.argv[1]); out.mkdir(parents=True, exist_ok=True)
FONT = "Bahnschrift, 'Segoe UI', Arial, sans-serif"     # small taglines only
S = 22                                                  # letter stroke, on a cap height of 100

# Centreline paths on a 100-high cap box; (width, path).
GLYPHS = {
    "P": (110, "M11 100 V11 H75 a24 24 0 0 1 24 24 V45 a24 24 0 0 1 -24 24 H11"),
    "H": (110, "M11 0 V100 M99 0 V100 M11 50 H99"),
    "O": (120, "M39 11 H81 a28 28 0 0 1 28 28 V61 a28 28 0 0 1 -28 28 H39 a28 28 0 0 1 -28 -28 V39 a28 28 0 0 1 28 -28Z"),
    "R": (110, "M11 100 V11 H75 a24 24 0 0 1 24 24 V45 a24 24 0 0 1 -24 24 H11 M62 69 L101 100"),
    "E": (100, "M97 11 H39 a28 28 0 0 0 -28 28 V61 a28 28 0 0 0 28 28 H97 M11 50 H82"),
    "V": (124, "M9 0 L62 92 L115 0"),
    "X": (120, "M12 0 L108 100 M108 0 L12 100"),
}

DEFS = """<linearGradient id="soft" gradientUnits="userSpaceOnUse" x1="0" y1="-11" x2="0" y2="111">
  <stop offset="0" stop-color="#ffffff"/><stop offset=".45" stop-color="#e4f4ff"/>
  <stop offset=".8" stop-color="#b4dcf8"/><stop offset="1" stop-color="#d8eeff"/></linearGradient>
<linearGradient id="green" gradientUnits="userSpaceOnUse" x1="0" y1="-11" x2="0" y2="111">
  <stop offset="0" stop-color="#f0ffd8"/><stop offset=".45" stop-color="#a6ef6a"/>
  <stop offset=".8" stop-color="#4cc33a"/><stop offset="1" stop-color="#8fe35c"/></linearGradient>
<linearGradient id="ringg" x1="0" y1="0" x2="1" y2="0">
  <stop offset="0" stop-color="#ff7a12"/><stop offset=".5" stop-color="#ffe28a"/><stop offset="1" stop-color="#ff7a12"/></linearGradient>
<radialGradient id="planet" cx=".35" cy=".3" r=".8">
  <stop offset="0" stop-color="#ffffff"/><stop offset=".18" stop-color="#9fe3ff"/>
  <stop offset=".55" stop-color="#1f7fe0"/><stop offset=".85" stop-color="#0b2f86"/><stop offset="1" stop-color="#061847"/></radialGradient>
<radialGradient id="fl-glow"><stop offset="0" stop-color="#fff"/><stop offset=".3" stop-color="#e2f7ff" stop-opacity=".55"/><stop offset="1" stop-color="#bfe9ff" stop-opacity="0"/></radialGradient>
<radialGradient id="fl-ray"><stop offset="0" stop-color="#fff"/><stop offset=".35" stop-color="#d6f2ff" stop-opacity=".6"/><stop offset="1" stop-color="#9fdcff" stop-opacity="0"/></radialGradient>
<radialGradient id="fl-halo"><stop offset=".68" stop-color="#7fe8ff" stop-opacity="0"/><stop offset=".78" stop-color="#7fe8ff" stop-opacity=".35"/>
  <stop offset=".86" stop-color="#ffc07a" stop-opacity=".3"/><stop offset=".94" stop-color="#ff8ad8" stop-opacity=".12"/><stop offset="1" stop-color="#ff8ad8" stop-opacity="0"/></radialGradient>
<filter id="glow" x="-50%" y="-50%" width="200%" height="200%"><feGaussianBlur stdDeviation="6"/></filter>
<filter id="backglow" x="-30%" y="-60%" width="160%" height="220%"><feGaussianBlur stdDeviation="9"/></filter>"""

def letters(text, gap=18):
    """Paths for text laid out from x=0; returns (svg paths, total width, list of (char, x, w))."""
    x, parts, placed = 0, [], []
    for ch in text:
        w, d = GLYPHS[ch]
        parts.append(f'<path transform="translate({x} 0)" d="{d}"/>'); placed.append((ch, x, w)); x += w + gap
    return "".join(parts), x - gap, placed

def styled(paths, fill, glow, outline="#0a2556", glow_op=.75):
    """Soft back glow, dark outline, soft gradient face, all from the same centrelines."""
    common = 'fill="none" stroke-linejoin="round" stroke-linecap="butt"'
    return (f'<g {common} stroke="{glow}" stroke-width="{S+26}" opacity="{glow_op}" filter="url(#backglow)">{paths}</g>'
            f'<g {common} stroke="{outline}" stroke-width="{S+9}">{paths}</g>'
            f'<g {common} stroke="url(#{fill})" stroke-width="{S}">{paths}</g>')

def sparkle(x, y, s, op=1.0):
    return (f'<path transform="translate({x} {y}) scale({s})" opacity="{op}" fill="#fff" '
            'd="M0-10 C1-2 2-1 10 0 C2 1 1 2 0 10 C-1 2 -2 1 -10 0 C-2-1 -1-2 0-10Z"/>')

def flare(x, y, s, op=1.0, ghosts=()):
    """A star as a lens flare: soft core, long thin rays, faint diagonals, a refraction halo; optional ghost discs."""
    g = "".join(f'<circle cx="{gx}" cy="{gy}" r="{gr}" fill="#bff0ff" opacity=".10"/>'
                f'<circle cx="{gx}" cy="{gy}" r="{gr}" fill="none" stroke="#ffd9a8" stroke-opacity=".18" stroke-width="1.2"/>'
                for gx, gy, gr in ghosts)
    return (f'{g}<g transform="translate({x} {y}) scale({s})" opacity="{op}">'
            '<circle r="10" fill="url(#fl-glow)"/><circle r="15" fill="url(#fl-halo)"/>'
            '<ellipse rx="36" ry="1" fill="url(#fl-ray)"/><ellipse rx=".9" ry="22" fill="url(#fl-ray)"/>'
            '<ellipse rx="10" ry=".55" fill="url(#fl-ray)" opacity=".5" transform="rotate(45)"/>'
            '<ellipse rx="10" ry=".55" fill="url(#fl-ray)" opacity=".5" transform="rotate(-45)"/>'
            '<circle r="1.7" fill="#fff"/></g>')

def backdrop(W, H, HZ, n_stars=140, seed=7, sun_r=260):
    """Night sky to a bright horizon, a neon grid floor running to the vanishing point, a sun glow. (defs, body)"""
    rnd = random.Random(seed); vx = W / 2
    grid = [f'<line x1="{vx}" y1="{HZ}" x2="{vx + i*90}" y2="{H}"/>' for i in range(-int(W/90)-8, int(W/90)+9)]
    y, step = HZ + 6, 6
    while y < H:
        grid.append(f'<line x1="0" y1="{y:.1f}" x2="{W}" y2="{y:.1f}"/>'); step *= 1.35; y += step
    stars = "".join(f'<circle cx="{rnd.uniform(0,W):.0f}" cy="{rnd.uniform(0,HZ*.72):.0f}" r="{rnd.choice([.8,1,1.2,1.8])}" '
                    f'fill="#fff" opacity="{rnd.uniform(.3,1):.2f}"/>' for _ in range(n_stars))
    defs = f"""<linearGradient id="sky" x1="0" y1="0" x2="0" y2="1">
  <stop offset="0" stop-color="#030a2e"/><stop offset=".45" stop-color="#0b3488"/>
  <stop offset=".85" stop-color="#3aa0ff"/><stop offset="1" stop-color="#d9f4ff"/></linearGradient>
<linearGradient id="floor" x1="0" y1="0" x2="0" y2="1">
  <stop offset="0" stop-color="#7fd0ff"/><stop offset=".08" stop-color="#0c2f7a"/><stop offset="1" stop-color="#030a2e"/></linearGradient>
<radialGradient id="sun" cx=".5" cy=".5" r=".5">
  <stop offset="0" stop-color="#fff"/><stop offset=".25" stop-color="#fff6d6" stop-opacity=".9"/>
  <stop offset=".6" stop-color="#ffb24a" stop-opacity=".25"/><stop offset="1" stop-color="#ff8a1f" stop-opacity="0"/></radialGradient>
<linearGradient id="fade" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#fff" stop-opacity="0"/><stop offset="1" stop-color="#fff"/></linearGradient>
<mask id="gridfade"><rect x="0" y="{HZ}" width="{W}" height="{H-HZ}" fill="url(#fade)"/></mask>"""
    body = f"""<rect width="{W}" height="{HZ}" fill="url(#sky)"/>
{stars}
<rect y="{HZ}" width="{W}" height="{H-HZ}" fill="url(#floor)"/>
<g stroke="#5fd8ff" stroke-width="1.6" opacity=".75" mask="url(#gridfade)">{''.join(grid)}</g>
<circle cx="{vx}" cy="{HZ}" r="{sun_r}" fill="url(#sun)"/>
<rect x="0" y="{HZ-1.5}" width="{W}" height="3" fill="#fff" opacity=".9"/>"""
    return defs, body

def wordmark(cx, y, size):
    """'PHOREVER' soft white-blue, 'X' green; centred on cx, cap top at y, cap height = size."""
    p1, w1, _ = letters("PHOREVER")
    gapx = 30
    px, wx, _ = letters("X")
    total = w1 + gapx + wx
    k = size / 100
    xo = w1 + gapx
    orbit_c = (xo + wx / 2, 50)
    orbit = (f'<g transform="rotate(-16 {orbit_c[0]} {orbit_c[1]})" opacity=".9">'
             f'<ellipse cx="{orbit_c[0]}" cy="{orbit_c[1]}" rx="120" ry="30" fill="none" stroke="#d8ffd0" stroke-width="5"/>'
             f'<circle cx="{orbit_c[0]+120}" cy="{orbit_c[1]}" r="8" fill="#fff"/></g>')
    return (f'<g transform="translate({cx - total*k/2} {y}) scale({k})">'
            f'{styled(p1, "soft", "#7fd4ff")}'
            f'<g transform="translate({xo} 0)">{styled(px, "green", "#7dff5a", outline="#0b3a12", glow_op=.9)}</g>'
            f'{orbit}{flare(orbit_c[0]+95, -18, 2.2)}</g>')

def ringed_planet(cx, cy, r, tilt=-18, moon=True, overlay=""):
    rx, ry, w = r * 1.7, r * 0.48, r * 0.13
    ring = (f'<ellipse cx="{cx}" cy="{cy}" rx="{rx}" ry="{ry}" fill="none" stroke="url(#ringg)" stroke-width="{w}"/>'
            f'<ellipse cx="{cx}" cy="{cy}" rx="{rx}" ry="{ry}" fill="none" stroke="#fff" stroke-opacity=".55" stroke-width="{w*0.18}"/>')
    cid = f"front{int(cx)}{int(cy)}"
    m = ""
    if moon:
        a = math.radians(28)
        mx, my = cx + rx * math.cos(a), cy + ry * math.sin(a)
        m = (f'<circle cx="{mx}" cy="{my}" r="{r*0.16}" fill="#fff" filter="url(#glow)" opacity=".8"/>'
             f'<circle cx="{mx}" cy="{my}" r="{r*0.1}" fill="#fff"/>')
    return f"""<clipPath id="{cid}"><rect x="{cx-rx*1.2}" y="{cy}" width="{rx*2.4}" height="{ry*2}"/></clipPath>
<g transform="rotate({tilt} {cx} {cy})">{ring}</g>
<circle cx="{cx}" cy="{cy}" r="{r}" fill="url(#planet)"/>
<ellipse cx="{cx-r*.3}" cy="{cy-r*.42}" rx="{r*.42}" ry="{r*.2}" fill="#fff" opacity=".35" transform="rotate(-25 {cx-r*.3} {cy-r*.42})"/>
{overlay}
<g transform="rotate({tilt} {cx} {cy})"><g clip-path="url(#{cid})">{ring}</g>{m}</g>"""

# ── icon: the planet with a P over it ────────────────────────────────────
pw, pd = GLYPHS["P"]
k = 3.1
p_over = (f'<g transform="translate({512 - pw*k/2 + 8} {548 - 50*k}) scale({k})">'
          f'{styled(f"<path d=\"{pd}\"/>", "soft", "#bff0ff", glow_op=.9)}</g>')
icon = f"""<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1024 1024" width="1024" height="1024">
<defs>{DEFS}
<linearGradient id="tile" x1="0" y1="0" x2="1" y2="1">
  <stop offset="0" stop-color="#f4fbff"/><stop offset=".45" stop-color="#a8dcff"/><stop offset="1" stop-color="#2f7fe0"/></linearGradient>
<linearGradient id="gloss" x1="0" y1="0" x2="0" y2="1">
  <stop offset="0" stop-color="#fff" stop-opacity=".85"/><stop offset="1" stop-color="#fff" stop-opacity="0"/></linearGradient>
<clipPath id="tileclip"><rect x="32" y="32" width="960" height="960" rx="220"/></clipPath></defs>
<rect x="32" y="32" width="960" height="960" rx="220" fill="url(#tile)"/>
<g clip-path="url(#tileclip)">
  <g stroke="#fff" stroke-opacity=".25" stroke-width="3">{''.join(f'<line x1="{i}" y1="32" x2="{i}" y2="992"/>' for i in range(96, 992, 64))}</g>
  {ringed_planet(512, 548, 255, overlay=p_over)}
  <path d="M32 32 H992 V420 C760 340 300 360 32 470Z" fill="url(#gloss)" opacity=".55"/>
</g>
<rect x="32" y="32" width="960" height="960" rx="220" fill="none" stroke="#ffffff" stroke-opacity=".9" stroke-width="10"/>
{sparkle(812, 214, 7)}{sparkle(236, 820, 3.5, .8)}
</svg>"""

# ── logo ──────────────────────────────────────────────────────────────────
ldefs, lbody = backdrop(2200, 400, 290, n_stars=160, seed=3, sun_r=230)
logo = f"""<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 2200 400" width="2200" height="400">
<defs>{DEFS}{ldefs}</defs>
{lbody}
{flare(120, 70, 1.8, .9)}{flare(2120, 240, 1.4, .8)}{flare(1500, 34, 1.0, .7)}
{wordmark(1080, 78, 136)}
<text x="1080" y="350" text-anchor="middle" font-family="{FONT}" font-weight="600" font-size="34" letter-spacing="14"
  fill="#bfe6ff" stroke="#0a2556" stroke-width="6" paint-order="stroke">NATIVE · RECOMPILED · EPISODE I &amp; II</text>
</svg>"""

# ── banner (README / GitHub social preview, 1280x640) ─────────────────────
W, H, HZ = 1280, 640, 430
bdefs, bbody = backdrop(W, H, HZ)
hexes = []
for (hx, hy, hs, op) in [(70, 300, 36, .25), (1150, 470, 34, .22), (60, 520, 30, .18), (980, 70, 18, .3)]:
    pts = " ".join(f"{hx+hs*math.cos(math.radians(60*k+30)):.1f},{hy+hs*math.sin(math.radians(60*k+30)):.1f}" for k in range(6))
    hexes.append(f'<polygon points="{pts}" fill="#bff0ff" fill-opacity="{op*0.5}" stroke="#e6faff" stroke-opacity="{op*2}" stroke-width="2"/>')
banner = f"""<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}">
<defs>{DEFS}
{bdefs}
</defs>
{bbody}
<g opacity=".95">{ringed_planet(175, 115, 70, tilt=-20)}</g>
<g opacity=".7">{ringed_planet(1150, 95, 30, tilt=15, moon=False)}</g>
{''.join(hexes)}
<g stroke="#fff" stroke-opacity=".35" stroke-width="2">
  <line x1="0" y1="96" x2="420" y2="96"/><line x1="0" y1="104" x2="300" y2="104"/>
  <line x1="860" y1="560" x2="1280" y2="560"/><line x1="980" y1="568" x2="1280" y2="568"/></g>
<circle cx="760" cy="{HZ-40}" r="14" fill="#fff" opacity=".25"/><circle cx="830" cy="{HZ-75}" r="7" fill="#ffd28a" opacity=".4"/>
<circle cx="520" cy="{HZ+40}" r="22" fill="none" stroke="#fff" stroke-opacity=".3" stroke-width="2"/>
{wordmark(640, 215, 92)}
<text x="640" y="372" text-anchor="middle" font-family="{FONT}" font-weight="600" font-size="22" letter-spacing="9"
  fill="#e6f7ff" stroke="#061a4a" stroke-width="5" paint-order="stroke">NATIVE RECOMPILATION · PC · STEAM DECK · ANDROID</text>
{flare(1238, 168, 2.2, ghosts=((1110, 225, 9), (960, 290, 15), (820, 350, 6)))}{flare(330, 60, 1.6, .8)}
</svg>"""

for name, svg in (("icon.svg", icon), ("logo.svg", logo), ("banner.svg", banner)):
    (out / name).write_text(svg, encoding="utf-8")
print("ok")
