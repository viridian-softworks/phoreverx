# Testing the native Linux build on Kubuntu (real GPU)

Build straight from this checkout on the Windows drive: it already has the generated code and `private/disc`.

## 1. Mount the Windows drive read-write

The game writes `shader_cache/` in the repo root. If Windows Fast Startup or hibernation is on, NTFS mounts
read-only: shut Windows down fully (or turn Fast Startup off) first. In Dolphin, click the drive to mount it; it
appears under `/media/$USER/<label>`.

## 2. Install dependencies and check Vulkan

```bash
sudo apt install build-essential cmake libssl-dev libsdl2-dev libvulkan1 vulkan-tools
vulkaninfo --summary
```

`vulkaninfo` should list the RTX 3080, not llvmpipe. If not, install the NVIDIA driver from Driver Manager.

## 3. Build (outside the NTFS tree)

```bash
P=/media/$USER/<label>/DevStuff/phorever
cmake -S "$P" -B ~/pso-build -DCMAKE_BUILD_TYPE=Release && cmake --build ~/pso-build -j$(nproc)
```

## 4. Run from the repo root, with a window and a copy of the test save

```bash
cp -r "$P/private/parity/testsave" ~/psosave
cd "$P" && RECOMP_SAVE_DIR=$HOME/psosave RECOMP_VK_PROFILE=1 ~/pso-build/pso_recomp 2> ~/pso-err.txt
```

- The window opens by default, as on Windows.
- Settings come from `pso.ini` in the repo root, the same file the Windows build uses (edit it by hand; there is no
  settings screen on Linux). Fullscreen, WindowScale, VSync, AnalogMovement and RightStickCamera apply;
  InternalScale, AspectRatio and FrameRate don't yet.
- Within a minute `~/pso-err.txt` should show `[VK] device: NVIDIA GeForce RTX 3080`. If it says llvmpipe, Vulkan
  isn't using the GPU.

## What to expect

- The window is the SDK's plain SDL one at 4:3 (resizable; `Fullscreen = 1` in `pso.ini`): no launch screens on
  Linux yet.
- Input: a USB/Xbox pad through SDL is most likely to work. Pad and keyboard are untested natively.
- USB comes up a second or two after launch (the 60 s seen in WSL was its slow access to the Windows drive).
- Sound should play through SDL, but is untested (WSL ran muted).

## If it doesn't get far

- If it stalls with the GPU named in the log, try `RECOMP_GPU=cpu` (the SDK's software renderer, slow) to tell a
  renderer problem from anything else. In WSL, llvmpipe stalls right after ONLINE GAME; Windows Vulkan does not.
- For a hang, `gdb -p $(pidof pso_recomp) -batch -ex "thread apply all bt" > ~/pso-bt.txt` (install `gdb`; if it
  refuses to attach, `sudo` it). Add `-ex "handle SIGSEGV nostop noprint"` when running the game under gdb: the
  emulated hardware registers fault on purpose.

## Optional: online

Online works on Linux against newserv (tested in WSL up to the lobby). With newserv running on the Windows PC (not at
the same time as Kubuntu on one machine, so another PC, or newserv built for Linux), set `[Online] Server` in `pso.ini`
or `PSO_SERVER=<host>:9500`.

## Bring back

`~/pso-err.txt` (or copy it into the repo) and what you saw. The `[GPU] ... fps` and `[VK-PROF]` lines show whether
Pioneer 2 holds 30 fps on the real GPU.

# Native on the Steam Deck (after Kubuntu)

The Linux build needs only SDL2, libstdc++ and glibc 2.34 or newer (Vulkan is loaded at run time), all already on
SteamOS 3. So build on Kubuntu (or in WSL) and copy it over; SteamOS needs no compiler.

1. On the build PC: `~/pso-build/pso_recomp`, plus the game folder's `private/disc` (1.9 GB) and `pso.ini`.
2. On the Deck (Desktop Mode), put them in one folder, e.g. `~/phorever/pso_recomp` and `~/phorever/private/disc`.
3. Run from that folder: `cd ~/phorever && RECOMP_VK_PROFILE=1 ./pso_recomp 2> ~/pso-err.txt`. For Game Mode, add a
   small script that does the same as a non-Steam game (no Proton).
4. Check the log names the Deck's GPU (`AMD Custom GPU 0405 (RADV VANGOGH)`), then go to the Pioneer 2 spots that ran
   at 18-20 fps under Proton. Bring back `~/pso-err.txt` and the frame rate there.
