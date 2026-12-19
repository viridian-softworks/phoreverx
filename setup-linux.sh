#!/usr/bin/env bash
# Build the game on Linux (a Steam Deck in Desktop Mode, say) from your own disc
# image, then play Phorever.exe through Proton:
#
#     bash setup-linux.sh ~/pso.iso
#
# "Phorever Setup.exe" can't build under Wine or Proton: zig.exe can't lock its
# cache there (Wine has no NtLockFile). This fetches the Linux builds of the
# same tools into toolchain/linux, each checked against its published SHA-256,
# and runs tools/setup_game.py with them. Zig cross-compiles the Windows game.
# From a clone, apply patches/sdk-local.patch to sdk/ first.
set -euo pipefail

if [ $# -ne 1 ]; then
    echo "Usage: bash setup-linux.sh <path to your PSO disc image>" >&2
    exit 2
fi
if [ "$(uname -m)" != x86_64 ]; then
    echo "This needs an x86-64 PC." >&2
    exit 1
fi
iso=$(realpath -- "$1")
cd -- "$(dirname -- "$(realpath -- "$0")")"

linux=toolchain/linux
downloads=$linux/downloads
mkdir -p "$downloads"

# name, version, url, sha256 (the versions in tools/package_setup.ps1, but for
# Python: python-build-standalone's build of the same 3.14)
fetch() {
    local file="$downloads/${4:0:8}-$(basename "$3")"
    if [ ! -f "$file" ]; then
        echo "Downloading $1 $2" >&2
        curl -fL --progress-bar -o "$file.part" "$3"
        mv "$file.part" "$file"
    fi
    if ! echo "$4  $file" | sha256sum -c --status; then
        rm -f "$file"
        echo "$3 does not have its published SHA-256. Run this again." >&2
        exit 1
    fi
    echo "$file"
}

# Unpacks a tarball into toolchain/linux/<dir>, once per version.
unpack() {
    local dir="$linux/$1" file
    [ "$(cat "$dir/.version" 2>/dev/null)" = "$2" ] && return
    file=$(fetch "$@")
    rm -rf "$dir"
    mkdir -p "$dir"
    tar -xf "$file" -C "$dir" --strip-components 1
    echo "$2" > "$dir/.version"
}

unpack zig 0.16.0 \
    https://ziglang.org/download/0.16.0/zig-x86_64-linux-0.16.0.tar.xz \
    70e49664a74374b48b51e6f3fdfbf437f6395d42509050588bd49abe52ba3d00
unpack cmake 4.4.3 \
    https://github.com/Kitware/CMake/releases/download/v4.4.3/cmake-4.4.3-linux-x86_64.tar.gz \
    d6c83076c575bc00b823522ac974bda66d0af05d6ddc30e739c12385cf32c6cc
unpack python 3.14.11 \
    https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-x86_64-unknown-linux-gnu-install_only.tar.gz \
    a4077fcbc4043af06bde0e6739bacc660dcbacb52d39d0f69287031f6113d018
python=$linux/python/bin/python3

# Zip archives: Python unpacks them.
if [ "$(cat "$linux/ninja/.version" 2>/dev/null)" != 1.13.2 ]; then
    file=$(fetch ninja 1.13.2 \
        https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-linux.zip \
        5749cbc4e668273514150a80e387a957f933c6ed3f5f11e03fb30955e2bbead6)
    rm -rf "$linux/ninja"
    "$python" -m zipfile -e "$file" "$linux/ninja"
    chmod +x "$linux/ninja/ninja"
    echo 1.13.2 > "$linux/ninja/.version"
fi
if ! "$python" -c "import capstone" 2>/dev/null; then
    file=$(fetch capstone 5.0.7 \
        https://files.pythonhosted.org/packages/15/3e/3a4f45dd4eda6fc8051f76bf3ed50ead6040d827000371211fbaaf057625/capstone-5.0.7-py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl \
        b809a9654844ce0d35099121a851ddd2ab2689df1ff6687037babcedcaae6391)
    "$python" -m zipfile -e "$file" "$("$python" -c "import sysconfig; print(sysconfig.get_path('purelib'))")"
fi

# The same messages "Phorever Setup.exe" shows; everything else is in logs/setup.log.
"$python" -u tools/setup_game.py "$iso" | while IFS= read -r line; do
    case $line in
        "@progress "*) line=${line#@progress }; printf '\r\033[K%3s%% %s' "${line%% *}" "${line#* }" ;;
        "@error "*) printf '\n%s\nSee logs/setup.log.\n' "${line#@error }"; exit 1 ;;
        "@done") printf '\n\nDone. In Steam, add %s as a non-Steam game and set it to use Proton.\n' "$PWD/Phorever.exe" ;;
        *) printf '\n%s\n' "$line" ;;
    esac
done
