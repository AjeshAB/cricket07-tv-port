# Cricket 07: Android TV port

An Android TV build of **[cricket07-whymickywhy](https://github.com/mickykharbanda/cricket07-whymickywhy)**
by Karan Singh (Micky). That project builds on
[Dhaiwat Pandya's Cricket 07 browser port](https://github.com/Dhaiwat10/cricket07-browser).
This fork adds an Android TV app and engine changes for cheap TV boxes.

No game files are included. You need your own copy of Cricket 07.

## What this fork adds

- **Native OpenGL ES 3 renderer** (`engine/host/render_gles.c`). Vertex shaders run on the GPU
  (vs.1.1 translated to GLSL), the game's vertex and index buffers stay on the GPU, and GL calls
  run on their own thread.
- **Xbox controller support.** The controller is picked out automatically from TV remotes and
  phone-remote apps. Buttons that TV firmware or key-remapping apps re-inject from a virtual
  device still reach the game (`android-tv/patches/`).
- **TV launcher** you can use with a remote: a USB importer, render resolution, an FPS/CPU/GPU
  overlay and 2-player mode.
- **Stability.** A new guest heap allocator with coalescing (no more "heap exhausted"), plus
  clean pause and resume on Home or input switching, without sound-restart loops.

## Tested on

| | JioSTB | TCL Smart TV |
|---|---|---|
| Device | JMSD200A (Amlogic), Android 11, 2 GB RAM | G10 (Realtek RTD6748), Android 14, 1.9 GB RAM |
| CPU / ABI | 4 × Cortex-A55 at 2.0 GHz, 32-bit userspace (`armeabi-v7a`) | 2 × Cortex-A75 at 1.32 GHz + 2 × Cortex-A55 at 1.17 GHz, 32-bit userspace (`armeabi-v7a`) |
| GPU | Mali-G31, OpenGL ES 3.2 | PowerVR, OpenGL ES 3.2 (`GL_EXT_buffer_storage`) |
| Display | 1080p TV, game rendered at 720p | 4K panel with a 1080p UI, game rendered at 720p, 900p or 1080p |
| Controller | Microsoft Xbox 360 controller (USB) | Android phone through the Google TV remote app (D-pad and A/B/X/Y, no sticks) |
| In a match | about 30 fps (28–39), up from 4–10 fps | 720p: 26–34 fps, up from 19–29; 1080p: about 13–25 fps (GPU-bound) |

The TCL needed its own fixes: 64 KiB of padding below the 32-bit guest memory window (it crashed
at startup without it), persistent fenced vertex buffers through `GL_EXT_buffer_storage` (its
PowerVR driver stalled on every buffer unmap), half-precision pixel shaders, depth discard at
present, and pinning the game and GL threads to the big cores. These switch on by GPU and CPU
type, so the JioSTB keeps its Mali path. Measurements are in `android-tv/performance/`.

## Build and install

See **[android-tv/README.md](android-tv/README.md)**. Performance notes and profiling commands
are in [android-tv/FPS_HANDOFF.md](android-tv/FPS_HANDOFF.md).

### Engine APK and game code

The APK holds only the engine (`libcricket.so` and SDL). The translated game code is a separate
file, `libgame-<abi>.so`, built from your own `Cricket07.exe`. The app loads it from the game files
at launch, so the APK contains no EA code.

- `android-tv/scripts/build_apk.sh` builds the APK. If `engine/out_all/` exists, it also writes
  `android-tv/app/build/outputs/game-code/libgame-arm64-v8a.so` and `libgame-armeabi-v7a.so`.
  Keep these private.
- Put them on the USB drive next to `Cricket07.exe` when importing. Or push them over adb with
  `android-tv/scripts/push_game_code.sh` (`push_game.sh` does this too).
- The app refuses game code built for a different engine version and says so on screen. Rebuild it
  after updating the app.
- `BUNDLE_GAME=1 build_apk.sh` builds the old all-in-one APK for your own use.

### Release builds (GitHub Actions)

`.github/workflows/release.yml` builds the engine APK, signs it and attaches it to a **draft**
release. It runs when you push a `v*` tag, or by hand from Actions → Release APK → Run workflow.
The job never sees any game code.

Add the signing key as repository secrets (Settings → Secrets and variables → Actions):
`RELEASE_KEYSTORE_BASE64` (`base64 -i your.keystore`), `RELEASE_KEYSTORE_PASSWORD`,
`RELEASE_KEY_ALIAS`, `RELEASE_KEY_PASSWORD`. Sign with the same key every time. If the key changes,
Android refuses the update, and uninstalling first deletes the imported game files. Locally built
APKs use `~/.android/debug.keystore` (alias `androiddebugkey`, passwords `android`).

Then release with `git tag v1.1.0 && git push origin v1.1.0`. Each CI build gets a higher
`versionCode`, so it installs over the previous one.

## Game files you need

Your own copy of Cricket 07: the unprotected `Cricket07.exe` (4,354,048 bytes, SHA-256
`d776dba0cc506b968f7d228e036cf42aeb4abe45a8d1ad0d7226cdebf91553a2`) plus the `Data/` and `Audio/`
folders, or the disc's `0en-uk_compressed.zip` and `1en-uk_compressed.zip`.
[android-tv/README.md](android-tv/README.md) explains how to get them onto the TV (USB import or adb).

None of these are in this repository or the released APK: no EA executables, Data/Audio archives,
generated game C code or compiled game code. You also need the game code (`libgame-<abi>.so`) built
from your exe; see "Engine APK and game code" above.

## Set it up with an AI coding agent

You can hand the whole setup to an AI coding agent that can run commands on your computer
(Claude Code, Codex, Cursor and similar). Fill in the three paths and the TV's IP address, then
paste this prompt:

````text
Help me sideload Cricket 07 onto my Android TV from my own PC copy of the game, using
https://github.com/AjeshAB/cricket07-tv-port.

My files:
- Game folder (installed game with Data/ and Audio/, or the disc/ISO contents): <path>
- Unprotected Cricket07.exe (on the disc: Crack/cricket07.exe): <path>
- Where to clone the repo: <path>
- TV IP address (Developer options > Network debugging is on): <tv-ip>

Steps:
1. Clone the repo. Read README.md and android-tv/README.md before running anything.
2. Check the exe: it must be 4,354,048 bytes with SHA-256
   d776dba0cc506b968f7d228e036cf42aeb4abe45a8d1ad0d7226cdebf91553a2. If it isn't, stop and tell me.
3. Check the tools, and tell me what's missing before installing anything: Android SDK with NDK r27
   or newer, JDK 17+, Python 3, Ghidra 12 (https://ghidra-sre.org).
4. Run android-tv/scripts/setup_deps.sh, then translate my exe with
   GHIDRA=<ghidra folder> android-tv/scripts/translate.sh "<exe path>".
5. Build with android-tv/scripts/build_apk.sh. The output is the APK plus
   android-tv/app/build/outputs/game-code/libgame-<abi>.so.
6. Run adb connect <tv-ip>:5555, and ask me to accept the prompt on the TV. Install the APK with
   adb install -r, then run android-tv/scripts/push_game.sh "<game folder>". It copies the game
   files and the game code.
7. Start it with: adb shell am start -n com.cricket07.tvport/com.micky.games.LauncherActivity
   Then tell me to press Play.

Rules:
- Use only my files. Never download Cricket 07, its data or a pre-built game code from anywhere.
- Never upload, publish or commit engine/out_all, the libgame-*.so files or any game file.
  They stay on my computer and my TV.
- Never uninstall the app on the TV without asking: that deletes the imported game files and saves.
- Before sending any key press to the TV, check which app is in front
  (adb shell dumpsys window | grep mCurrentFocus). Don't press keys while another app has focus.
- If a step fails, show me the error and the fix you propose before changing any files.
````

The agent needs to run commands on your machine. A chat-only assistant can't do this. The
translation step takes a few minutes, mostly Ghidra's analysis.

## Repository layout

- `android-tv/`: the Android TV app (Gradle project, launcher, scripts, SDL patch).
- `engine/`: the upstream translator, host, runtime and build tools. `engine/host/` holds the
  platform code, including the GLES renderer, DirectInput/DirectSound emulation and the guest heap.
  `engine/README.md` covers translating the exe and the desktop and browser builds.
- `engine/tests/`: host-side checks for the vertex shader batcher, retained buffers, the render
  queue and pause handling.
- `mods/`, `mod-tools/`: the 2026 roster packs and the tools to build them from your own
  `Data/data.gob`. On the TV, install them with `android-tv/scripts/install_roster.py`.
- `site/`, `tools/`: the original project's browser launcher and site build.

## Credits

- **Cricket 07** is by EA Sports / Electronic Arts, which is not affiliated with and does not
  sponsor this project.
- **Browser port and recompiled engine:** [Dhaiwat Pandya](https://github.com/Dhaiwat10/cricket07-browser)
  and contributors. Its README credits Stephan Cilliers for the Rugby 06 scheduler/netplay port and
  controller support.
- **cricket07-whymickywhy** (roster mods, save tools, installer fixes):
  [Karan Singh (Micky)](https://github.com/mickykharbanda/cricket07-whymickywhy).
- **Android TV port:** Ajesh AB.
- Fonts (Bricolage Grotesque, DM Sans) are open fonts; their licenses are in `LICENSES/`.

## License

The code is MIT-licensed. Keep the included upstream `LICENSE` with any redistributed code. The MIT
license covers the code only. It doesn't cover EA's game, its data, or team and player trademarks,
and it doesn't let you redistribute them. No compatibility is promised with every game release or
existing mod.
