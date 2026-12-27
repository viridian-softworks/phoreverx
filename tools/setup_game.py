"""Build the game from the player's own disc image: unpack it, recompile its
program to C, and compile that with Zig (or, with --native on Linux, with the
system's compiler into a Linux executable).

The setup program (frontend/setup_run.cpp) runs this and shows what it prints:

    @progress <0-100> <what it is doing>
    @error <what went wrong, and what to do>
    @done

Everything the tools print goes to logs/setup.log. From a clone:

    .venv\\Scripts\\python.exe tools\\setup_game.py <pso.iso>

On Linux, setup-linux.sh fetches the tools and runs this, with --native unless
told otherwise; --native needs a C/C++ compiler and the SDL2, OpenSSL and
libepoxy headers. That needs cmake and ninja (and zig, without --native) on
PATH where there is no toolchain folder, and patches/sdk-local.patch applied
to sdk/. Nothing is undone after a failure:
running it again goes on from the files that are there.
"""

import hashlib
import math
import os
import re
import shutil
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SDK = os.path.join(ROOT, "sdk")
DISC = os.path.join(ROOT, "private", "disc")
BUILD = os.path.join(ROOT, "build", "player")
LOG = os.path.join(ROOT, "logs", "setup.log")
NATIVE = "--native" in sys.argv[1:]
GAME = "PhoreverX" if NATIVE else "PhoreverX.exe"

sys.path.insert(0, SDK)
from tools.xiso.xdvdfs import Xiso, XisoError  # noqa: E402

# default.xbe of the US disc, the only version the fixes in src/ are made for.
XBE_SHA1 = "c6615a685c58d8b6eae5dcb95fc0945fc4415da8"
# Besides the disc image's own size: the generated code and the build.
BUILD_BYTES = 3 << 29
# PSO looks for the Xbox's dashboard before it starts. The updater on its disc
# is new enough to pass for it (notes/plan.md, step 5).
DASHBOARD = ("xboxdash.xbe", "XODash/xonlinedash.xbe")

CODE_SECTIONS = "D3D,D3DX,DSOUND,XONLINE,XNET,PSGSFD00,PSGSFD_I,PSGSFD_B,PSGSFD_P,XPP"
XBE = "../private/disc/default.xbe"
# The stages that run in sdk/, as in notes/plan.md, step 3: what the player is
# told, the seconds each takes, and the tool.
PIPELINE = (
    ("Reading the game's program", 2,
     ["xbe_parser", XBE, "--json", "../private/disc/default_analysis.json"]),
    ("Finding the game's functions", 130,
     ["disasm", XBE, "--text-only", "--extra-sections", CODE_SECTIONS,
      "--seed-functions", "../config/seed_functions.json"]),
    ("Sorting the game's functions", 10, ["func_id", XBE]),
    ("Working out how they are called", 5, ["abi_analysis", XBE]),
    ("Translating the game", 90,
     ["recomp", XBE, "--all", "--split", "250", "--gen-dir", "../src/recomp/gen",
      "--exclude-manual", "../src/recomp_manual.c",
      "--manual-functions", "../config/manual_functions.json"]),
)
UNPACK_SECONDS = 40
CONFIGURE_SECONDS = 100     # Zig builds its C++ library on the first use
COMPILE_SECONDS = 70


class SetupError(Exception):
    """Something the player can act on."""


class Progress:
    """The bar. Stages take their share by the seconds they are expected to
    need; one that can't say how far it is creeps towards its end."""

    def __init__(self):
        self.total = (UNPACK_SECONDS + CONFIGURE_SECONDS + COMPILE_SECONDS
                      + sum(seconds for _, seconds, _ in PIPELINE))
        self.before = self.seconds = 0
        self.text = self.shown = ""
        self.lock = threading.Lock()

    def stage(self, text, seconds):
        with self.lock:
            self.before += self.seconds
            self.seconds = seconds
            self.text = text
            self.started = time.monotonic()
            self.known = None
        log("== %s ==" % text)
        self.show()

    def part(self, done):
        with self.lock:
            self.known = done
        self.show()

    def show(self):
        with self.lock:
            part = self.known
            if part is None:
                part = 0.95 * (1 - math.exp(-1.5 * (time.monotonic() - self.started) / self.seconds))
            line = "@progress %d %s" % (100 * (self.before + part * self.seconds) / self.total, self.text)
            if line != self.shown:
                print(line, flush=True)
                self.shown = line


progress = Progress()
log_file = None


def log(text):
    log_file.write("[%s] %s\n" % (time.strftime("%H:%M:%S"), text))
    log_file.flush()


def run(args, cwd, env=None, on_line=None):
    """Run a tool with its output in the log. Raises if it fails."""
    log(subprocess.list2cmdline(args))
    with subprocess.Popen(args, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, encoding="utf-8", errors="replace") as p:
        for line in p.stdout:
            log_file.write(line)
            if on_line:
                on_line(line)
    log_file.flush()
    if p.returncode:
        raise SetupError("%s failed." % progress.text)


def tool(name, bundled):
    # setup-linux.sh fetches the Linux tools into toolchain/linux.
    if os.name == "nt":
        path = os.path.join(ROOT, "toolchain", *bundled) + ".exe"
    else:
        path = os.path.join(ROOT, "toolchain", "linux", *bundled)
    path = path if os.path.exists(path) else shutil.which(name)
    if not path:
        raise SetupError("%s is missing. Unpack the whole download again, then start the setup from there." % name)
    return path


def unpack(iso_path):
    """Check that it's the right disc, and copy its files to private/disc."""
    try:
        iso = Xiso(iso_path)
    except XisoError:
        raise SetupError("This file is not an Xbox disc image.")
    with iso:
        files = [(folder, e) for folder, e in iso.walk()]
        xbe = iso.find("default.xbe")
        sha1 = hashlib.sha1(iso.read(xbe)).hexdigest() if xbe else None
        log("%s: default.xbe is %s" % (iso_path, sha1))
        if sha1 != XBE_SHA1:
            raise SetupError("This is not the disc the setup needs: the US version of "
                             "Phantasy Star Online Episode I & II for the Xbox.")

        todo = []
        for folder, e in files:
            parts = [p for p in folder.split("/") if p] + [e.name]
            if any(p in ("", ".", "..") or any(c in p for c in '/\\:') for p in parts):
                raise SetupError("This disc image is damaged.")
            to = os.path.join(DISC, *parts)
            if not os.path.exists(to) or os.path.getsize(to) != e.size:
                todo.append((e, to))
        total = sum(e.size for e, _ in todo)
        free = shutil.disk_usage(ROOT).free
        if free < total + BUILD_BYTES:
            raise SetupError("There is not enough room on this drive: the setup needs %.1f GB, and %.1f GB is free."
                             % ((total + BUILD_BYTES) / 1e9, free / 1e9))
        done = 0
        for e, to in todo:
            iso.extract(e, to)
            done += e.size
            progress.part(done / total)

    for name in DASHBOARD:
        to = os.path.join(DISC, name)
        os.makedirs(os.path.dirname(to), exist_ok=True)
        shutil.copyfile(os.path.join(DISC, "dashupdate.xbe"), to)


def recompile():
    # Independent of the player's own Python settings.
    env = {k: v for k, v in os.environ.items() if not k.startswith("PYTHON")}
    env["PYTHONUTF8"] = "1"
    for text, seconds, (module, *args) in PIPELINE:
        progress.stage(text, seconds)
        run([sys.executable, "-u", "-m", "tools." + module, *args], SDK, env)


def compile_game():
    cmake = tool("cmake", ["cmake", "bin", "cmake"])
    ninja = tool("ninja", ["ninja", "ninja"])
    if NATIVE:
        # The system's compiler, for Linux itself.
        build = os.path.join(ROOT, "build", "player-linux")
        target = []
        env = None
    else:
        build = BUILD
        zig = tool("zig", ["zig", "zig"])
        target = ["-DZIG_EXE=" + zig,
                  "-DCMAKE_TOOLCHAIN_FILE=" + os.path.join(ROOT, "cmake", "zig-windows.cmake")]
        # Zig's cache goes with the build, not into the player's profile.
        env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=os.path.join(BUILD, "zig-cache"),
                   ZIG_LOCAL_CACHE_DIR=os.path.join(BUILD, "zig-cache"))

    def steps(line):
        m = re.match(r"\[(\d+)/(\d+)\]", line)
        if m:
            progress.part(int(m[1]) / int(m[2]))

    progress.stage("Getting ready to build the game", CONFIGURE_SECONDS)
    run([cmake, "-S", ROOT, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
         "-DCMAKE_MAKE_PROGRAM=" + ninja, *target], ROOT, env)
    progress.stage("Building the game", COMPILE_SECONDS)
    run([cmake, "--build", build, "--target", "pso_recomp"], ROOT, env, steps)

    # The game runs from here: it finds private/disc from its working folder.
    try:
        if NATIVE:
            # A new file rather than over the running one, which Linux allows
            # to be replaced but not written.
            shutil.copy2(os.path.join(build, "pso_recomp"), os.path.join(ROOT, GAME + ".new"))
            os.replace(os.path.join(ROOT, GAME + ".new"), os.path.join(ROOT, GAME))
        else:
            shutil.copyfile(os.path.join(build, "pso_recomp.exe"), os.path.join(ROOT, GAME))
        shutil.copytree(os.path.join(build, "ui"), os.path.join(ROOT, "ui"), dirs_exist_ok=True)
    except PermissionError:
        raise SetupError("The game is running. Close it and try again.")


def main():
    global log_file

    args = [a for a in sys.argv[1:] if a != "--native"]
    if len(args) != 1:
        sys.exit(__doc__)
    sys.stdout.reconfigure(encoding="utf-8")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    log_file = open(LOG, "w", encoding="utf-8")

    def creep():
        while True:
            time.sleep(1)
            progress.show()

    try:
        progress.stage("Copying the disc", UNPACK_SECONDS)
        threading.Thread(target=creep, daemon=True).start()
        unpack(args[0])
        recompile()
        compile_game()
    except (SetupError, XisoError, OSError) as e:
        log("FAILED: %r" % e)
        print("@error %s" % e, flush=True)
        return 1
    log("Done.")
    print("@done", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
