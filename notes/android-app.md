# Android app plan

Draft, 2026-12-21. Follows step 4 of "Path to Android" in `plan.md` (the game runs on an RG476H through `adb`, 30 fps,
passes 62-66) and spells out steps 5 and 6. Facts marked (check) are expected, not tried.

## Approach

- **Reuse the Linux window.** `frontend/window_sdl.cpp`, the launch and settings screens and the pads all run on SDL2, which has
  an Android version. Its picture goes through OpenGL 3.3; Android has OpenGL ES 3.2, which RmlUi's GL3 renderer already
  supports. The game keeps drawing with Vulkan and hands the window a finished frame, as on Linux. No Vulkan
  swapchain in the first version.
- **No Gradle.** A script compiles SDL's Java files and packs the APK with Google's build tools, so there is less to
  download and pin.
- **Two stages.** First a personal APK with the game compiled in, for our own testing only: it contains game code, so it is never
  shared. Then the version for players: an app without game code, which builds the game on the device from their own disc image.
- **Requirements:** 64-bit ARM, Vulkan 1.3, Android 11 or newer (what we compile for now). Sideloaded, not on Google Play.

## Steps

Each ends with a check on the RG476H.

1. **Boots as an app.** The game as `libmain.so` started by SDL's activity; SDL2 rebuilt with its real Android drivers;
   the window's GL calls and shaders for OpenGL ES (BGRA upload, `#version`); screens and fonts readable by the app; disc
   files and saves in the app's own folder (`Android/data/<app>/files`, filled over `adb` for now); logs to a file; frame rate 30 by default.
   Risks: the app sandbox may refuse something `adb` allows (`memfd_create` for the 28 RAM mirrors), and Android's runtime
   has its own SIGSEGV handler in front of ours, which the game's memory traps rely on.
   *Check: launch screen, then Pioneer 2, with picture and the handheld's own controls, at 30 fps.*
   Done except the handheld's own controls, which need a person (pass 68): the app is in `android/`.
2. **Plays properly.** Sound through SDL; leaving and returning to the app (the game must stop, its sound too, and
   the OpenGL context may be gone on return); a save in progress finishes before the app stops; the Back button; full screen;
   the guest core picked by speed, as `android_field.sh` does; hide settings that make no sense there.
   *Check: a 30-minute session with Home, sleep and return; saves intact; note frame times cold and hot.* That decides whether
   the drawing thread needs splitting across two cores.
   Done (pass 70), except the handheld's own buttons across Home and sleep. Heat is no problem: 31 to 35 C over half an hour, and
   frame times stay the same. The drawing thread keeps up in Forest 1 at 1280x960 and 60 fps, but not looking across Pioneer 2's
   shops (over half the frames are slow).
3. **Setup on the device.** The generated code becomes its own library, apart from the runtime. The app takes the player's disc
   image through the file picker, unpacks it, translates the game and compiles it, with Python and Clang shipped inside the app.
   Everything else is prebuilt. No PC is needed.
   Tried over `adb` on the RG476H, 2026-12-21, with Termux's Clang 21, LLD, Python 3.14 and Capstone: about 16 minutes
   (unpacking 14 s, finding functions 485 s, sorting and calling conventions 30 s, translating 239 s, compiling 102 files at
   -O3 175 s, linking 1 s). The generated code is identical to the PC's, and the result plays at the same speed. Memory use
   peaked about 1 GB above idle; battery 24 to 27 C, no throttling reported.
   To do: speed up finding functions (half the time, one core); trim the tools (100 MB to download, up to 590 MB unpacked).
   Done (pass 71): the file picker; the setup goes on with the screen off or the app away, and after an interruption.
   Tried in a test app as well (pass 67): one run from a clean install took 15 min 56 s, and the result loads and holds about
   30 fps. Android refuses to run Clang from the app's data folder, so the tools are packed as the app's native libraries (107 MB
   APK); loading the compiled `libgame.so` from the data folder works (Android 13, target SDK 36; newer versions not tried).
   *Check: a clean install, from disc image to Pioneer 2, without a PC.*
4. **Other devices.** 16 KB pages, Adreno GPUs, a phone with a Bluetooth pad, then a touch overlay.

Later: frame rates above 30, handing Vulkan frames to the window without the copy, online play.

## Decided when we get there

- Step 4: whether touch controls matter enough for a first release, or pads only.
