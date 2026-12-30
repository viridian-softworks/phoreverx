"""The Android app's launcher icon: art/icon.svg drawn at each density by headless Edge (or Chrome).
Usage: make_android_icon.py [browser.exe]   (writes android/res/mipmap-*/ic_launcher.png)"""
import pathlib, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
BROWSER = sys.argv[1] if len(sys.argv) > 1 else r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"
SIZES = {"mdpi": 48, "hdpi": 72, "xhdpi": 96, "xxhdpi": 144, "xxxhdpi": 192}

with tempfile.TemporaryDirectory() as tmp:
    for name, n in SIZES.items():
        page = pathlib.Path(tmp) / ("%d.html" % n)
        page.write_text('<html><body style="margin:0;background:transparent"><img src="%s" width="%d" height="%d">'
                        '</body></html>' % ((ROOT / "art" / "icon.svg").as_uri(), n, n))
        out = ROOT / "android" / "res" / ("mipmap-" + name) / "ic_launcher.png"
        out.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([BROWSER, "--headless=new", "--disable-gpu", "--hide-scrollbars", "--window-size=%d,%d" % (n, n),
                        "--default-background-color=00000000", "--screenshot=" + str(out), page.as_uri()],
                       check=True, capture_output=True)
        print(out)
