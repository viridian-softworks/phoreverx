"""Runs in the app (Setup.java): builds libgame.so from the player's disc image.

    python3 build_game.py <the app's data folder, with pso.iso>

Prints what it is doing for the screen; the rest goes to setup.log there. The
translation is tools/setup_game.py's, the same as on a PC. obj/done says the
game's own code is compiled: then only linking is left, as after an update of
the app. An interrupted build goes on from the last stage it finished (the
"stages" file) and the files it had compiled. pso.iso is deleted once unpacked.
"""

import glob
import os
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed

FILES = os.path.dirname(os.path.abspath(__file__))
DATA = sys.argv[1]
ROOT = FILES + "/root"
GEN = ROOT + "/src/recomp/gen"
OBJ = FILES + "/obj"
SO = FILES + "/libgame.so"
STAGES = FILES + "/stages"

sys.path.insert(0, ROOT + "/tools")
sys.argv = [sys.argv[0]]
import setup_game  # noqa: E402

TARGET = ["--target=aarch64-none-linux-android30", "--sysroot=" + FILES + "/sysroot",
          "-resource-dir=" + FILES + "/t/lib/clang/21"]
CFLAGS = ["-O3", "-DNDEBUG", "-DANDROID", "-std=gnu11", "-fPIC", "-fvisibility=hidden", "-pthread", "-w",
          "-fdata-sections", "-ffunction-sections", "-funwind-tables", "-fstack-protector-strong",
          "-D_FORTIFY_SOURCE=2"]
CFLAGS += ["-I" + ROOT + d for d in ("/src", "/src/recomp/gen", "/sdk/include", "/sdk/src", "/sdk/src/kernel",
                                     "/sdk/src/platform")]
start = time.time()


class Progress:
    text = ""

    def stage(self, text, seconds):
        self.text = text
        setup_game.log("%.0f s: %s" % (time.time() - start, text))
        print(text + "...", flush=True)

    def part(self, done):
        print("%s... %d%%" % (self.text, done * 100), flush=True)


def finished(name):
    return os.path.exists(STAGES) and name in open(STAGES).read().split("\n")


def finish(name):
    with open(STAGES, "a") as f:
        f.write(name + "\n")


def run(args):
    r = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    if r.returncode:
        setup_game.log("%s\n%s" % (args[-1], r.stdout[-8000:]))
        raise setup_game.SetupError("%s failed." % progress.text)


def translate():
    os.makedirs(DATA + "/private/disc", exist_ok=True)
    os.makedirs(ROOT + "/private", exist_ok=True)
    if not os.path.lexists(ROOT + "/private/disc"):
        os.symlink(DATA + "/private/disc", ROOT + "/private/disc")
    if not finished("disc"):
        progress.stage("Copying the disc", 0)
        setup_game.unpack(DATA + "/pso.iso")
        finish("disc")
        os.remove(DATA + "/pso.iso")
    # Not setup_game.recompile(), which drops PYTHONHOME.
    for text, seconds, (module, *args) in setup_game.PIPELINE:
        if finished(module):
            continue
        progress.stage(text, seconds)
        if module == "recomp":
            shutil.rmtree(OBJ, ignore_errors=True)      # compiled from the code this replaces
        setup_game.run([sys.executable, "-u", "-m", "tools." + module, *args], setup_game.SDK)
        finish(module)


def compile_file(source):
    obj = "%s/%s.o" % (OBJ, os.path.basename(source))
    run([FILES + "/bin/clang", *TARGET, *CFLAGS, "-o", obj + ".part", "-c", source])
    os.replace(obj + ".part", obj)      # only a whole one counts when going on after an interruption


def compile_all():
    progress.stage("Compiling the game", 0)
    os.makedirs(OBJ, exist_ok=True)
    # The largest first, so the last ones to finish are short.
    sources = sorted(glob.glob(GEN + "/*.c"), key=os.path.getsize, reverse=True)
    sources = [s for s in sources if not os.path.exists("%s/%s.o" % (OBJ, os.path.basename(s)))]
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        for n, job in enumerate(as_completed([pool.submit(compile_file, s) for s in sources]), 1):
            job.result()
            progress.part(n / len(sources))
    open(OBJ + "/done", "w").close()
    if os.path.exists(STAGES):
        os.remove(STAGES)


def link():
    progress.stage("Linking the game", 0)
    args = []
    for line in open(FILES + "/rt/link.txt").read().split("\n"):
        if line == "@GEN@":
            args += sorted(glob.glob(OBJ + "/*.o"))
        else:
            args.append(FILES + "/" + line if line.startswith("rt/") else line)
    if os.path.exists(SO):
        os.remove(SO)
    run([FILES + "/bin/clang++", *TARGET, "--ld-path=" + FILES + "/bin/ld.lld", "-shared", "-nostdlib++", "-pthread",
         "-Wl,-Bsymbolic", "-Wl,--gc-sections", "-Wl,--undefined=phoreverx_main", "-Wl,--undefined=JNI_OnLoad", *args,
         "-Wl,-Bstatic", "-lc++_static", "-lc++abi", "-Wl,-Bdynamic", "-o", SO])
    # Not stripped: SuspendThread looks the game's functions up in it (win32_compat.c).
    os.chmod(SO, 0o500)


setup_game.log_file = open(DATA + "/setup.log", "w", encoding="utf-8")
progress = setup_game.progress = Progress()
try:
    if not os.path.exists(OBJ + "/done"):
        # Test builds: a "gen" folder with the translated game, to skip the long part.
        if os.path.isdir(DATA + "/gen"):
            for f in glob.glob(DATA + "/gen/*.[ch]"):
                shutil.copy(f, GEN)
        else:
            translate()
        compile_all()
    link()
    setup_game.log("%.0f s: done" % (time.time() - start))
except (setup_game.SetupError, setup_game.XisoError, OSError) as e:
    setup_game.log("FAILED: %r" % e)
    print(e, flush=True)
    sys.exit(1)
