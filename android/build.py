"""Builds the Android app without Gradle, from a Windows PC.

    python android/build.py <tools folder>

The APK, android/build/phoreverx.apk, has no game code: our own code compiled, the
recompiler, and Clang and Python (Termux's) to build the game on the device
(build_game.py). The tools folder has:

    ndk/            Android's NDK
    platform/       the SDK platform (android.jar)
    build-tools/    the SDK build tools
    sdl/            SDL2's source, for its Java side
    app/            this project configured with the NDK, SDL2 and OpenSSL (Ninja)
    termux.tar      Termux's clang, lld, python and capstone, unpacked under t/
    ninja.exe

A folder of these can be made of links. JAVA_HOME is the JDK. The key is a debug
key, made here on the first build: an app signed with another key can't
update this one.
"""

import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__)).replace("\\", "/")
REPO = os.path.dirname(HERE)
TOOLS = os.path.abspath(sys.argv[1]).replace("\\", "/")
JDK = os.environ["JAVA_HOME"].replace("\\", "/") + "/bin/"
LLVM = TOOLS + "/ndk/toolchains/llvm/prebuilt/windows-x86_64"
SYSROOT = LLVM + "/sysroot"
APP = TOOLS + "/app"
BUILD_TOOLS = TOOLS + "/build-tools/"
ANDROID_JAR = TOOLS + "/platform/android.jar"
OUT = HERE + "/build"
LIBS = OUT + "/lib/arm64-v8a/"
ARCH = "aarch64-linux-android"


def run(*args, cwd=None):
    r = subprocess.run(args, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    if r.returncode:
        sys.exit("%s failed:\n%s" % (args[0], r.stdout[-4000:]))
    return r.stdout


def read(path):
    with open(path, "rb") as f:
        return f.read()


class Tools(zipfile.ZipFile):
    """tools.zip: what the app unpacks into its data folder."""

    def put(self, name, data):
        if name not in self.NameToInfo:
            self.writestr(name, data)

    def tree(self, source, to, want=lambda path: True):
        for folder, folders, files in os.walk(source):
            folders[:] = [d for d in folders if d not in ("__pycache__", "output", "gen", ".pytest_cache")]
            for f in files:
                path = os.path.join(folder, f).replace("\\", "/")
                if want(path):
                    self.put(to + path[len(source):], read(path))


def headers(path):
    return path.endswith((".h", ".inc"))


def add_runtime(z):
    """Our own code, compiled, and link.txt: the order to link it in, with @GEN@ for the game's."""
    ninja = read(APP + "/build.ninja").decode()
    rule = ninja[ninja.index("build pso_recomp: "):]
    inputs = [i for i in rule[:rule.index("\n")].split(" | ")[0].split()[3:] if "/gen/" not in i]
    libraries = [w.replace("C$:", "C:") for w in re.search(r"LINK_LIBRARIES = (.*)", rule)[1].split()]
    run(TOOLS + "/ninja.exe", "-C", APP, *[w for w in libraries if w.endswith(".a") and ":" not in w])

    # An executable's files are compiled for one: these again, for a library.
    listed = run(TOOLS + "/ninja.exe", "-C", APP, "-t", "compdb")
    commands = json.loads(listed[listed.index("["):])
    commands = {c["output"].replace("\\", "/"): c for c in commands if c["file"].endswith((".c", ".cpp"))}

    def compile_own(name):
        c = commands[name]
        out = "%s/obj/%s.o" % (OUT, os.path.basename(c["file"]))
        command = re.sub(r" -MD -MT \S+ -MF \S+", "", c["command"]).replace("-fPIE", "-fPIC -fvisibility=hidden")
        command = re.sub(r" -o \S+", lambda m: ' -o "%s"' % out, command)
        r = subprocess.run(command, cwd=c["directory"], stderr=subprocess.PIPE, text=True)
        if r.returncode:
            raise SystemExit(r.stderr[-4000:])
        return out

    order = []

    def add(path):
        name = "rt/%02d_%s" % (len(order), os.path.basename(path))
        data = read(path)
        for slash in "/", "\\":       # libraries name the files they were made from
            home = ("Users" + slash + os.environ["USERNAME"]).encode()
            data = data.replace(home, home[:6] + b"x" * (len(home) - 6))
        z.put(name, data)
        order.append(name)

    with ThreadPoolExecutor(8) as pool:
        for out in pool.map(compile_own, inputs):
            add(out)
    run(LLVM + "/bin/clang.exe", "--target=%s30" % ARCH, "-O2", "-fPIC", "-c", HERE + "/host_android.c",
        "-o", OUT + "/obj/host_android.c.o")
    add(OUT + "/obj/host_android.c.o")
    order.append("@GEN@")
    for w in libraries:
        if w.startswith("-"):
            order.append(w)
        else:
            add(w if ":" in w else APP + "/" + w)
    z.put("rt/link.txt", "\n".join(order))


def add_sources(z):
    """The recompiler, and the headers the translated game includes."""
    z.tree(REPO + "/sdk/tools", "root/sdk/tools")
    z.tree(REPO + "/sdk/include", "root/sdk/include")
    z.tree(REPO + "/sdk/src", "root/sdk/src", headers)
    z.tree(REPO + "/src", "root/src", lambda p: headers(p) or p.endswith("/recomp_manual.c"))
    z.tree(REPO + "/config", "root/config")
    z.put("root/tools/setup_game.py", read(REPO + "/tools/setup_game.py"))
    z.put("root/src/recomp/gen/recomp_types.h", read(REPO + "/sdk/templates/runtime/recomp_types.h"))
    z.put("build_game.py", read(HERE + "/build_game.py"))
    z.tree(REPO + "/frontend/ui", "ui")
    for f in ("LatoLatin-Regular.ttf", "LatoLatin-Bold.ttf", "LICENSE.txt"):
        z.put("ui/" + f, read(REPO + "/extern/RmlUi/Samples/assets/" + f))


def add_sysroot(z):
    z.tree(SYSROOT + "/usr/include", "sysroot/usr/include",
           lambda p: "/include/c++/" not in p and not re.search(r"/include/(arm|i686|x86_64|riscv64)[^/]*-linux", p))
    lib = "/usr/lib/" + ARCH
    z.tree(SYSROOT + lib + "/30", "sysroot" + lib + "/30")
    for f in os.listdir(SYSROOT + lib):
        if f.endswith(".a"):
            z.put("sysroot%s/%s" % (lib, f), read(SYSROOT + lib + "/" + f))
    for folder, _, files in os.walk(LLVM + "/lib/clang"):
        if folder.replace("\\", "/").endswith("/lib/linux/aarch64"):
            for f in files:
                if f.endswith(".a"):
                    z.put("sysroot%s/%s" % (lib, f), read(folder + "/" + f))


def add_termux(z):
    """Programs and libraries become lib*.so in the APK, the only files Android lets
    the app run; links.txt gives their real names back. The rest goes in tools.zip."""
    tar = tarfile.open(TOOLS + "/termux.tar")
    members = {m.name: m for m in tar}
    prefix = "/data/local/tmp/phorever/rc/"    # where termux.tar was made
    done, links = {}, []

    def real(name):
        while not members[name].isfile() or members[name].islnk():
            to = members[name].linkname
            if members[name].islnk():
                name = to
            elif to.startswith("/"):
                name = to.removeprefix(prefix)
            else:
                name = os.path.normpath(os.path.dirname(name) + "/" + to).replace("\\", "/")
        return name

    def data(name):
        return tar.extractfile(members[real(name)]).read()

    def needs(path):
        found = re.findall(r"\(NEEDED\).*\[(.*)\]", run(LLVM + "/bin/llvm-readelf.exe", "-d", path))
        return [n for n in found if "t/lib/" + n in members]

    def native(name, link):
        path = real(name)
        if path not in done:
            stem = os.path.basename(path).split(".so")[0].replace(".", "_").removeprefix("lib")
            so = "lib%s%s.so" % ("run_" if "/bin/" in path else "", stem.replace("++", "pp").replace("-", "_"))
            assert so not in done.values(), so
            done[path] = so
            with open(LIBS + so, "wb") as f:
                f.write(data(name))
            run(LLVM + "/bin/llvm-strip.exe", "--strip-unneeded", LIBS + so)
            for n in needs(LIBS + so):
                native("t/lib/" + n, "link/" + n)
        line = "%s %s" % (link, done[path])
        if line not in links:
            links.append(line)

    native("t/bin/clang", "bin/clang")
    native("t/bin/clang", "bin/clang++")
    native("t/bin/lld", "bin/ld.lld")
    native("t/bin/python3.14", "bin/python3")
    native("t/lib/libcapstone.so", "link/libcapstone.so")
    # Python modules the recompiler doesn't use, and the libraries only they need.
    unused = re.compile(r"/(__pycache__|idlelib|tkinter|ensurepip|turtledemo|config-3[^/]*)/"
                        r"|/lib-dynload/(_ssl|_hashlib|_sqlite3|_curses|_curses_panel|readline|_dbm|_gdbm)\.")
    for name, m in members.items():
        if m.isdir() or not re.match(r"t/lib/(python3\.14|clang/21/include)/", name) or unused.search(name):
            continue
        if real(name) in members:
            z.put(name, data(name))
        if name.endswith(".so"):
            with open(OUT + "/module.so", "wb") as f:
                f.write(data(name))
            for n in needs(OUT + "/module.so"):
                native("t/lib/" + n, "link/" + n)
    z.tree(REPO + "/.venv/Lib/site-packages/capstone", "t/lib/python3.14/site-packages/capstone",
           lambda p: p.endswith(".py"))
    z.put("t/lib/clang/21/lib/aarch64-none-linux-android30/libclang_rt.builtins.a",
          data("t/lib/clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a"))
    z.put("links.txt", "\n".join(links) + "\n")


def add_licences(z):
    z.put("licenses/THIRD_PARTY_NOTICES.md", read(REPO + "/THIRD_PARTY_NOTICES.md"))
    z.put("licenses/SDL2/LICENSE.txt", read(TOOLS + "/sdl/LICENSE.txt"))
    wanted = re.compile(r"(licen[sc]e|copying|notice|copyright|ftl)[^/]*$", re.I)
    for name, folder in (("xboxrecomp", REPO + "/sdk"), *((d, REPO + "/extern/" + d) for d in os.listdir(REPO + "/extern"))):
        for where in ("", "/LICENSES", "/docs", *("/deps/" + d for d in ("json", "libjuice", "plog", "usrsctp"))):
            for f in os.listdir(folder + where) if os.path.isdir(folder + where) else ():
                path = "%s%s/%s" % (folder, where, f)
                if os.path.isfile(path) and (wanted.search(f) or where == "/LICENSES"):
                    z.put("licenses/%s%s/%s" % (name, where, f), read(path))
    with tarfile.open(TOOLS + "/termux.tar") as tar:
        for m in tar:
            if m.isfile() and m.name.startswith("t/share/doc/") and wanted.search(m.name):
                z.put("licenses/termux/" + m.name[len("t/share/doc/"):], tar.extractfile(m).read())
        # These two are links to texts Termux has elsewhere; xz has the same ones.
        for name, text in (("libiconv", "COPYING.LGPLv2.1"), ("zstd", "COPYING.GPLv2")):
            z.put("licenses/termux/%s/%s" % (name, text), tar.extractfile("t/share/doc/liblzma/" + text).read())


def package():
    sources = [HERE + "/java/org/phoreverx/" + f for f in os.listdir(HERE + "/java/org/phoreverx")]
    sdl = TOOLS + "/sdl/android-project/app/src/main/java/org/libsdl/app/"
    sources += [sdl + f for f in os.listdir(sdl)]
    run(JDK + "javac.exe", "-nowarn", "-source", "11", "-target", "11", "-encoding", "UTF-8", "-cp", ANDROID_JAR,
        "-d", OUT + "/classes", *sources)
    classes = [os.path.join(d, f) for d, _, fs in os.walk(OUT + "/classes") for f in fs]
    run(JDK + "java.exe", "-cp", BUILD_TOOLS + "lib/d8.jar", "com.android.tools.r8.D8", "--release", "--min-api", "30",
        "--lib", ANDROID_JAR, "--output", OUT, *classes)
    run(BUILD_TOOLS + "aapt2.exe", "compile", "--dir", HERE + "/res", "-o", OUT + "/res.zip")
    run(BUILD_TOOLS + "aapt2.exe", "link", "-I", ANDROID_JAR, "--manifest", HERE + "/AndroidManifest.xml",
        "-o", OUT + "/unsigned.apk", OUT + "/res.zip")
    with zipfile.ZipFile(OUT + "/unsigned.apk", "a", zipfile.ZIP_DEFLATED) as z:
        z.write(OUT + "/classes.dex", "classes.dex")
        z.write(OUT + "/tools.zip", "assets/tools.zip", zipfile.ZIP_STORED)
        for f in os.listdir(LIBS):
            z.write(LIBS + f, "lib/arm64-v8a/" + f)
    run(BUILD_TOOLS + "zipalign.exe", "-f", "4", OUT + "/unsigned.apk", OUT + "/aligned.apk")
    key = REPO + "/private/android-debug.keystore"
    if not os.path.exists(key):
        run(JDK + "keytool.exe", "-genkeypair", "-keystore", key, "-storepass", "android", "-keypass", "android",
            "-alias", "debug", "-keyalg", "RSA", "-validity", "10000", "-dname", "CN=PhoreverX debug")
    run(JDK + "java.exe", "-jar", BUILD_TOOLS + "lib/apksigner.jar", "sign", "--ks", key, "--ks-pass", "pass:android",
        "--out", OUT + "/phoreverx.apk", OUT + "/aligned.apk")


shutil.rmtree(OUT, ignore_errors=True)
for d in (LIBS, OUT + "/obj", OUT + "/classes"):
    os.makedirs(d)
with Tools(OUT + "/tools.zip", "w", zipfile.ZIP_DEFLATED) as z:
    add_runtime(z)
    add_sources(z)
    add_sysroot(z)
    add_termux(z)
    add_licences(z)
package()
print("%s/phoreverx.apk: %.0f MB" % (OUT, os.path.getsize(OUT + "/phoreverx.apk") / 1e6))
