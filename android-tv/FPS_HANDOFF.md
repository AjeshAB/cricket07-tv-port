# Hand-off: raise FPS on two 32-bit Android TV devices

Goal: make Cricket 07 run as fast as possible on **both** devices below, with one APK. Target: a
steady 30 fps in a match on the JioSTB (it is at about 30 now) and as close to 30 as the TCL TV
allows (it is at 6–10 fps in loading screens and menus; in-match not yet measured).
Numbers here were measured on the real devices on 2026-12-07 (JioSTB) and 2026-12-09 (TCL).

## The devices

| | JioSTB JMSD200A | TCL Smart TV (G10) |
|---|---|---|
| SoC | Amlogic | Realtek RTD6748 |
| CPU | 4 × Cortex-A55 at 2.0 GHz | **2 × Cortex-A75 at 1.32 GHz (cpu2, cpu3) + 2 × Cortex-A55 at 1.17 GHz (cpu0, cpu1)** |
| Userspace | 32-bit only (`armeabi-v7a`), Android 11 | 32-bit only (`armeabi-v7a`), Android 14 |
| RAM | 2 GB | 1.9 GB |
| GPU | Mali-G31 MP1, GLES 3.2, has `GL_EXT_disjoint_timer_query` | PowerVR (driver reports "PowerVR SGX, OpenGL ES 3.2 build 23.2@6491706"), **no timer queries** |
| Display | 1920×1080 | 3840×2160 panel, UI at 1920×1080 |
| Render default | 1280×720, scaled up | 1280×720, scaled up |
| adb | not reachable right now | `adb connect <tv-ip>:5555` |

The TCL's big cores are clocked much lower than the JioSTB's, so the single game thread is the
likely limit there too, plus whatever the PowerVR driver costs per draw. Measure before assuming.

## State of the renderer (already done, don't redo)

1. Native GLES 3 renderer (`render_gles.c`) instead of wgpu; Mali Vulkan crashes in the driver.
2. Guest heap rewritten (`core.c`); stable at ~100–115 MB.
3. armv7 wgpu static library no longer overrides libc `memcpy` (`build_android.sh` renames its
   `__aeabi_mem*` symbols).
4. Vertex shaders on the GPU: `CMD_DRAW_VS` + `vs_to_glsl` (vs.1.1 → GLSL ES 3.00).
5. Retained GPU buffers: D3D vertex/index buffers mirrored as GL buffers keyed on buffer id +
   version, native topology, base vertex via attribute offsets. `setprop debug.cricket07.glmode 4`
   disables it for A/B.
6. GL submission worker thread: the game thread records, a worker owns EGL and executes; bounded
   queue (32 MB / 2 frames). `setprop debug.cricket07.glthread 0` disables it.
7. Pause/resume: the game thread parks in `b_GetCurrentPosition` (dsound.c) and in
   `cmd_flush(ends_frame)` (render_rec.c) while the app is in the background.
8. JioSTB result: a match went from 4–10 fps to 28–39 fps; it is CPU-bound on the game thread.
9. Game code is a separate library: `libcricket.so` (engine, in the APK) dlopens `libgame.so`
   (translated game, imported with the game files, copied to `code_cache` by the app). The game
   activity runs in its own process (`:game`).
10. 32-bit guest window has 64 KiB of padding below it (the TCL crashed reading guest 0xFFFFFFFF).

## Tried and rejected

- `glBufferSubData` for the stream rings (`glmode` bit 2): **about 1 fps, the game freezes, then
  DirectSound's restore loop leaks the heap until it crashes. Never make it the default.**
- `glDrawRangeElements` (`glmode` bit 1): no clear gain on Mali.
- `setFixedSize` for a smaller surface: Mali doesn't scale it.

## Ideas worth measuring (both devices unless noted)

1. **Profile the TCL first.** simpleperf on the game thread and the GL worker; `[glprof]`
   (`setprop debug.cricket07.glprof 1`) for the GL split. No timer queries there, so GPU % is not
   shown; use simpleperf on the GL worker and frame timing to tell GPU-bound from CPU-bound.
2. **Thread placement on big.LITTLE (TCL):** keep the game thread and the GL worker on cpu2/cpu3
   (A75), audio and helpers on the A55s. Check `/proc/<pid>/task/*/stat` field 39. Only pin if it
   measurably helps; detect big cores from `cpu_capacity` or `cpuinfo_max_freq`, never hard-code
   CPU numbers per device.
3. **Per-GPU paths:** PowerVR may prefer different buffer upload strategies than Mali (e.g. buffer
   orphaning, persistent ring sizes, `glMapBufferRange` flags). Choose by `GL_RENDERER` at startup,
   keep the Mali path exactly as it is unless you measured it faster on the JioSTB too, and log the
   chosen path once at startup.
4. **Dynamic buffer uploads:** about 4–5 MB per frame is still re-uploaded on the JioSTB. Find which
   buffers are rewritten every frame and whether ranges or fewer uploads help.
5. **Compiler flags for the 32-bit build:** try `-mcpu=cortex-a55` / `-mtune` (both devices are
   ARMv8.2 cores running AArch32). **Keep `-ffp-contract=off -frounding-math`** (netplay lockstep).
   The game code lives in `libgame.so`, so flags for `out_all` can differ from the engine's.
6. `__thread` on armv7 below API 29 goes through emutls; check whether it shows up in profiles.
7. Smarter defaults: e.g. 540p by default when the device is slow (measured at startup), if that
   helps on the TCL. The launcher already offers 540p / 720p / 1080p / native.

## Build, install, measure

```sh
# repo root (macOS; Android SDK + NDK 28 at ~/Library/Android/sdk; deps already set up)
ABIS=armeabi-v7a GRADLE_ARGS="-PversionCode=<N> -PversionName=<label>" ./android-tv/scripts/build_apk.sh
#   -> APK (engine) + android-tv/app/build/outputs/game-code/libgame-armeabi-v7a.so
#   the TV has versionCode 6 installed: use 7, 8, ... or the install is refused as a downgrade
export ANDROID_SERIAL=<tv-ip>:5555
adb install -r android-tv/app/build/outputs/apk/release/app-release.apk
./android-tv/scripts/push_game_code.sh      # only when out_all or runtime.h changed (libgame.so)
adb shell setprop debug.cricket07.log 1     # engine log to logcat (next start); set 0 when done
adb logcat -s cricket07:*                    # [fps], [mem] every ~2 s, [gles] at start
adb shell simpleperf record --app com.cricket07.tvport -e cpu-clock -f 2000 --duration 10 -o /data/local/tmp/perf.data
adb shell simpleperf report -i /data/local/tmp/perf.data --sort comm,symbol -n | head -60
```

The game process is `com.cricket07.tvport:game`. Engine and game code must agree on
`rc_game_engine_id` (a hash of `engine/runtime/runtime.h`): if you change `runtime.h`, rebuild and
push `libgame.so` too, or the game refuses to start.

Correctness checks:
- `engine/tests/`: `vs_batch_equiv.c`, `retained_cache_test.py`, `render_queue_test.py`,
  `audio_pause_test.py`, `android_pause_test.c`, `geometry_equiv.c` (headers have the commands).
- On the TV: no `GLSL rejected` / `stays on the CPU` lines, `[mem]` guest heap stable, no
  `[dsound] audio output stalled`, the picture unchanged, and Home → wait → resume still works.

## Rules

- **The owner uses the TV.** Before any `adb shell input keyevent`, check
  `adb shell dumpsys window | grep mCurrentFocus`; press nothing if another app is in front. In
  the launcher, confirm which button has focus (uiautomator dump) before DPAD_CENTER. Prefer
  `setprop` switches for A/B tests over reinstalling: an install restarts the game.
- Never uninstall the app or clear its data: that deletes the imported game files.
- Don't change the application ID (`com.cricket07.tvport`), the Java package `com.micky.games` or
  `CricketActivity` (JNI symbols are bound to them).
- `engine/out_all`, `libgame-*.so`, `game/` and everything under the TV's game folder come from the
  owner's own copy of the game: never commit, upload or publish them.
- Work on the git branch you are given; commit there with clear messages; don't push and don't
  touch `main`. Don't edit `mods/`.
- Report every number you measured, before and after, per device, and say plainly what you could
  not measure (e.g. the JioSTB while it is offline).
