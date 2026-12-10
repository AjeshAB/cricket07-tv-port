# Cricket 07 — Android TV edition

An Android TV app around the recompiled engine in `../engine` (from
[cricket07-whymickywhy](https://github.com/mickykharbanda/cricket07-whymickywhy)), built for a TV and an Xbox controller:
leanback launcher entry and banner, a setup screen you can drive with a remote, an in-app importer
for USB drives, and engine changes for the things a TV does that a phone doesn't.

No game files or game code are included. You need your own copy of Cricket 07.

## What's different from the phone build

| | |
|---|---|
| **Xbox controller** | Read through SDL's GameController mapping, so the Xbox layout reaches the game as the PlayStation-style pad its `controltypes.csv` expects (A=✕, B=○, X=□, Y=△, LB/RB=L1/R1, LT/RT=L2/R2, View=Select, Menu=Start). LB/LT also hold the loft modifier. |
| **Right controller, automatically** | TV remotes and HDMI-CEC bridges show up as "controllers" too. Before, whichever enumerated first took the game's only pad slot. Now a controller with sticks takes slot 0 as soon as it connects. In 1-player mode, any pad you press a button on takes over. |
| **Stick drift** | Radial dead zone (XInput's 7849) with rescaling, so worn sticks don't walk fielders off on their own. |
| **Pointer mode** | **L3 + R3** together: left stick moves the mouse cursor, A clicks, B right-clicks. This covers PC-only screens, because a TV has no touchscreen to fall back on. |
| **Remote** | D-pad navigates, centre selects (S), Back is Escape, Play/Pause pauses. |
| **Home / input switch** | The engine parks the game thread before Android destroys the surface, then builds a fresh one on return. The match resumes where it was. Previously this killed the process. |
| **Render resolution** | 720p by default (540p, 1080p and native in settings), and the TV scales it up. The engine sizes its swap chain from the real window buffer. On a Mali-G31 box the GPU is the limit: about 13 fps at 1080p and about 29 fps at 720p in the menus. |
| **32-bit TV boxes** | Many boxes (e.g. JioSTB, Amlogic budget boxes) run a 32-bit userspace on a 64-bit CPU. The APK carries both `arm64-v8a` and `armeabi-v7a` libraries. The 32-bit build uses the same compact guest-memory layout as the WebAssembly port. |
| **Local 2-player** | Setting on the launcher: offers the game two controllers. |
| **Renderer** | Native OpenGL ES 3 by default (Vulkan through wgpu is still in settings, but Mali Vulkan drivers crash on some boxes). Vertex shaders run on the GPU, the game's buffers stay on the GPU, and GL calls run on their own thread: about 30 fps in a match on a Mali-G31 box. |
| **Remapping apps and TV firmware** | Some TV firmwares and key-filtering apps (accessibility services, Key Mapper) re-inject the controller's buttons from a virtual device. Those buttons are handed back to the real controller (`patches/sdl-gamepad-virtual-device.patch`, applied by `setup_deps.sh`). Analogue input (sticks, D-pad, triggers) can't be recovered this way. If those don't respond, turn off the app that filters keys. |
| **Overlay** | FPS meter (on by default in settings) with game-thread CPU %, all-core CPU % and GPU % (from GL timer queries). |

## Build

On macOS with Android Studio's SDK + NDK (r27+) installed:

```sh
# 1. once: SDL2 (both ABIs, plus its Java glue with this repo's patch) and wgpu-native v27
android-tv/scripts/setup_deps.sh

# 2. once per executable: translate your Cricket07.exe to C (needs Ghidra 12 + JDK 21;
#    Android Studio's bundled JBR works)
export JAVA_HOME="/Applications/Android Studio.app/Contents/jbr/Contents/Home"
GHIDRA=~/ghidra_12.1.4_PUBLIC android-tv/scripts/translate.sh "/path/to/CRICKET_07/Crack/cricket07.exe"

# 3. build the APK (both ABIs); INSTALL=1 also installs it on the connected TV.
#    ABIS=armeabi-v7a builds only the 32-bit library (about a minute) for a 32-bit box.
android-tv/scripts/build_apk.sh
```

Tested on a JioSTB (JMSD200A, Amlogic, 4 × Cortex-A55, Mali-G31, 2 GB RAM, Android 11, 32-bit userspace)
with a USB Xbox 360 controller: about 30 fps in a match at 720p.
Also tested on a TCL Smart TV (G10: Realtek RTD6748, 2 × Cortex-A75 + 2 × Cortex-A55, PowerVR, 1.9 GB RAM,
Android 14, 32-bit userspace) with an Android phone as the controller: 26–34 fps in a match at 720p,
about 13–25 fps at 1080p. Render resolution can be 540p, 720p, 900p, 1080p or native. The engine reserves
a 1040 MB guest window there and runs at about 250 MB PSS, because archive views are file-backed.

The output is `android-tv/app/build/outputs/apk/release/app-release.apk`. It is signed with the debug
key so it installs directly; use your own key for anything you distribute. The APK holds only the
engine. The game code from step 2 is written separately to
`android-tv/app/build/outputs/game-code/libgame-<abi>.so` and travels with the game files (see below).
Keep it private.

## Getting the game onto the TV

The app needs the unprotected **Cricket07.exe** (4,354,048 bytes; on the disc it's `Crack/cricket07.exe`)
plus `Data/` and `Audio/`, **or** the disc's `0en-uk_compressed.zip` and `1en-uk_compressed.zip`.
It also needs the game code built from that exe: `libgame-armeabi-v7a.so` and/or
`libgame-arm64-v8a.so` (copying both is fine; the app picks the right one). Either layout works with
both methods below.

- **USB drive.** Copy the files and the `libgame-*.so` files to a drive, plug it into the TV, and
  choose *Import game files*. If the drive has no game code, the app keeps what it already imported.
  The disc archives are unpacked straight from the drive.
- **Network.** Turn on *Developer options › Network debugging* on the TV, run
  `adb connect <tv-ip>:5555`, then `android-tv/scripts/push_game.sh "/path/to/CRICKET_07"`.
  This also pushes the game code. After a rebuild, `android-tv/scripts/push_game_code.sh` updates
  only the game code. Use this method if the TV has no folder picker (some don't).

Files go to `/sdcard/Android/data/com.cricket07.tvport/files/cricket07/game`. Saves go next to
them in `userdata/`, and they survive re-importing the game.

## Notes

- **2026 rosters:** `android-tv/scripts/install_roster.py modern-2026` installs the IPL 2026 sides
  and India's ODI squad (squad data from `mod-tools/fetch_ipl_sources.py`). `world-2026` installs
  every nation's 2026 squads, the IPL sides and the dream XIs instead, and `--restore` puts the
  original teams back. It patches `data.gob` on the TV over adb the same reversible way the browser
  launcher does. Close the game first.
- A 2 GB TV box is tight: the game maps about 0.6 GB of archives, and DXT textures are expanded to
  RGBA on GPUs without BC compression (most Mali parts). Close other apps if it gets killed while
  loading.
- The Java package must stay `com.micky.games` and the activity `CricketActivity`, because the
  engine's JNI symbols are bound to that name. The application ID is separate
  (`com.cricket07.tvport`), so the phone app can be installed alongside.
