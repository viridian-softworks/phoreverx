"""The Windows icon for pso_recomp.exe and PhoreverX Setup.exe: art/icon.svg drawn at each size by headless Edge
(or Chrome), packed as PNGs in one .ico.
Usage: make_windows_icon.py [browser.exe]   (writes art/icon.ico)"""
import pathlib, struct, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
BROWSER = sys.argv[1] if len(sys.argv) > 1 else r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"
SIZES = (16, 20, 24, 32, 40, 48, 64, 256)

pngs = []
with tempfile.TemporaryDirectory() as tmp:
    for n in SIZES:
        page, png = pathlib.Path(tmp) / ("%d.html" % n), pathlib.Path(tmp) / ("%d.png" % n)
        page.write_text('<html><body style="margin:0;background:transparent"><img src="%s" width="%d" height="%d">'
                        '</body></html>' % ((ROOT / "art" / "icon.svg").as_uri(), n, n))
        subprocess.run([BROWSER, "--headless=new", "--disable-gpu", "--hide-scrollbars", "--window-size=%d,%d" % (n, n),
                        "--default-background-color=00000000", "--screenshot=" + str(png), page.as_uri()],
                       check=True, capture_output=True)
        pngs.append(png.read_bytes())

# ICONDIR, then one ICONDIRENTRY a size (0 means 256), then the PNGs.
ico = struct.pack("<HHH", 0, 1, len(SIZES))
offset = 6 + 16 * len(SIZES)
for n, data in zip(SIZES, pngs):
    ico += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32, len(data), offset)
    offset += len(data)
out = ROOT / "art" / "icon.ico"
out.write_bytes(ico + b"".join(pngs))
print(out)
