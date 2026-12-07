# Hand-off: raise in-match FPS on a 32-bit Android TV box

Goal: get a Cricket 07 match from **~15 fps to 30 fps** on the TV below. Menus already run at 25–37 fps.
Everything here was measured on the real device on 2026-12-07.

## The device

| | |
|---|---|
| Box | JioSTB JMSD200A (Amlogic), Android 11, 2 GB RAM |
| CPU | 4 × Cortex-A55 (CPU part 0xd05) at 2.0 GHz, **32-bit userspace only** (`armeabi-v7a`) |
| GPU | Mali-G31 (1 core), OpenGL ES 3.2, driver r25p1. Has `GL_EXT_disjoint_timer_query`. No BC/DXT textures. |
| Display | 1920×1080; the game renders at 1280×720 and is blitted up |
| adb | `adb connect <tv-ip>:5555` (the owner uses this TV, see "Rules") |

## Where the time goes now (in a match)

Overlay readout: **15 fps · CPU 95% game thread, 28% all cores · GPU 51%**.
**The bottleneck is one CPU core**, the game thread. The GPU is idle half the time.

simpleperf on the game thread (`Thread-2`): game code (`f_*`, recompiled x86) 37%,
Mali driver (`libGLES_mali.so`) 40%, kernel 6%, everything else 20%.

GL timing per 70 ms frame (`setprop debug.cricket07.glprof 1`, logs `[glprof]` every 120 frames):

| | ms per frame | calls |
|---|---|---|
| `glDrawElements` (GPU-vertex-shader draws) | **19.2** | 247 |
| raw vertex copy into the stream ring | 5.5 | 247 |
| index copy (+ u32→u16) into the ring | 3.7 | 247 |
| per-draw state setup (textures, samplers, blend, viewport) | 3.0 | 292 |
| `glUniform4fv(c[96])` vertex shader constants | 2.8 | 247 |
| CPU-vertex-shader draws (`glDrawArrays`) | 1.5 | 45 |
| swap | 0.9 | 1 |

About 37 ms of the 70 ms is GL work on the game thread; the other ~33 ms is the game itself plus the
D3D8 recorder.

## Architecture (what to read first)

The game is `Cricket07.exe` translated to C (`engine/out_all/recomp_*.c`, 185 MB, generated, do not
edit by hand). Its Direct3D 8 calls land in the host:

- `engine/host/render_rec.c`: the **recorder**. It turns D3D8 state and draws into commands
  (`render_cmd.h`: CMD_DRAW with CPU-transformed 88-byte `CVert`s, or **CMD_DRAW_VS**: raw vertex range
  + indices + 96 vertex shader constants, with the vertex shader run on the GPU).
  Natively, each command is executed as soon as it is recorded (`cmd_end()`), **on the game thread**.
- `engine/host/render_gles.c`: the **OpenGL ES 3 / EGL executor** (Android default). It has an FBO
  cache, state cache, sampler objects, a stream VBO ring, GPU vertex shader programs (`vs_program`),
  timer queries for the GPU %, and `[glprof]` instrumentation.
- `engine/host/vshader.c`: the D3D vs.1.1 interpreter (`vs_run`), a 64-lane SoA batch version
  (`vs_run_batch`), and **`vs_to_glsl`**, which translates vs.1.1 to GLSL ES 3.00.
- `engine/host/pshader.c`: the ps.1.x translator (`ps_to_glsl` / `ps_to_wgsl`).
- `engine/host/render_wgpu.c`: the wgpu (Vulkan/GL) executor, plus the FPS/CPU/GPU overlay tick
  (`gpu_fps_tick`). Mali Vulkan crashes in the driver on this box, so GLES is the default.
- `engine/host/core.c`: the guest heap (boundary-tag allocator, 160 bins, coalescing). It has been
  stress-tested; don't change it casually.
- `engine/host/dsound.c`: DirectSound on SDL audio. It has a watchdog: if the audio callback stalls,
  the buffers are advanced silently, otherwise the game "restores" DirectSound in a loop and leaks the
  heap until it crashes. **Anything that drops the game below about 2 fps for long triggers the stall
  path, so test that the frame rate never collapses.**
- `android-tv/`: the Java app (launcher settings, `CricketActivity` overlay), Gradle, scripts.

## Already done (don't redo)

1. Native GLES renderer instead of wgpu: the menus went from crashing to 25 fps.
2. Guest heap rewritten: fixed "heap exhausted" at 457 MB; the heap stays at ~115 MB in a match.
3. The armv7 wgpu static library was overriding libc `memcpy` with a slow Rust one. Its
   `__aeabi_mem*` symbols are renamed with llvm-objcopy in `build_android.sh`.
4. `vs_constants()` once per draw instead of per vertex; `vs_run_batch` (SoA, bit-identical).
5. **Vertex shaders on the GPU** (CMD_DRAW_VS + `vs_to_glsl`): a match went from ~7 to ~15 fps.
6. Overlay: fps, game-thread CPU %, all-core CPU %, GPU % (timer queries).

## Tried and rejected

- `glBufferSubData` for the stream rings instead of `glMapBufferRange(UNSYNCHRONIZED|INVALIDATE_RANGE)`:
  **about 1 fps**, the game froze. Keep mapping.
- `glDrawRangeElements` instead of `glDrawElements`: no clear gain.
  Both are still behind `setprop debug.cricket07.glmode` bits 1 and 2; the default 0 is the good path.
- Mali Vulkan via wgpu: SIGSEGV inside `libGLES_mali.so`.
- `setFixedSize` for a smaller surface: Mali doesn't scale it (picture in the top-left corner).

## Ideas, roughly in order of expected payoff

1. **Stop re-uploading static geometry every draw.** The game's vertex and index buffers are mostly
   static D3D buffers. Mirror each D3D vertex/index buffer as a GL buffer, keyed on the buffer object
   plus a version bumped on `Lock`/`Unlock`, and draw straight from it with the original index format,
   `base_vertex` and start index. Use `glDrawElements` with a byte offset; there is no BaseVertex in
   ES 3.0, but ES 3.2 has `glDrawElementsBaseVertex`, and this driver is 3.2. Strips and fans can be
   drawn as `GL_TRIANGLE_STRIP`/`GL_TRIANGLE_FAN` directly instead of expanded to lists. This removes
   the vertex copy, the index copy, the u32→u16 conversion, and very likely most of the 19 ms in
   `glDrawElements`: Mali scans index buffers on the CPU to find the vertex range, and caches that
   scan only for buffers that don't change.
2. **Move GL submission off the game thread.** Natively, commands run inline (`cmd_end`). The web
   build already queues command chunks to another thread (`web_queue_chunk`). Doing the same on
   Android (a GL thread that owns the EGL context, plus a double-buffered command stream) would overlap
   the ~37 ms of GL work with the game's ~33 ms. The 3 idle cores make this attractive. Watch out for:
   CMD_READBACK (synchronous; the game reads pixels back), texture uploads that reference guest memory,
   CMD_DRAW_VS reading `stream_ptr` from guest memory (must be copied or kept alive), and the
   park/resume lifecycle (`gles_set_background`).
3. **Constants as a UBO** (or only upload the changed range): 2.8 ms for 247 × 1.5 KB `glUniform4fv`.
4. **Compiler flags for the 32-bit build**: `build_android.sh` uses `-O2 -mfpu=neon -mthumb` with the
   default armv7-a CPU. Try `-mcpu=cortex-a55` (AArch32 armv8.2) and compare. **Keep
   `-ffp-contract=off -frounding-math`**: netplay lockstep against desktop/web peers needs identical
   floating point. Maybe profile-guided optimisation for `out_all` (the hot `f_*` functions are spread
   thin, so PGO/layout may help more than local tuning).
5. `__thread` on armv7 below API 29 goes through emutls (`__emutls_get_address` ~0.5–2%). Caching the
   TLS pointer in hot paths, or raising the minimum API, would remove it.
6. A 540p render option already exists in the launcher, but the GPU is not the limit, so it barely helps.

## Build, install, measure

```sh
# from the repo root (macOS, Android SDK + NDK r27+; deps already set up)
ABIS=armeabi-v7a ./android-tv/scripts/build_apk.sh        # ~1 min for the 32-bit library
export ANDROID_SERIAL=<tv-ip>:5555
adb install -r android-tv/app/build/outputs/apk/release/app-release.apk
adb logcat -s cricket07:*            # [fps] and [mem] once a second, [gles] at start, [glprof] when enabled
adb shell setprop debug.cricket07.glprof 1                 # GL timing breakdown (read on first command)
# CPU profile (the manifest is profileable):
adb shell simpleperf record --app com.micky.games.cricket07tv -e cpu-clock -f 2000 --duration 10 -o /data/local/tmp/perf.data
adb shell simpleperf report -i /data/local/tmp/perf.data --comms Thread-2 --sort symbol -n | head -40
```

Call-graph unwinding through the 32-bit Mali driver doesn't work (neither `fp` nor `dwarf`); use the
`[glprof]` timers instead.

Correctness checks:
- `engine/tests/vs_batch_equiv.c`: `vs_run` vs `vs_run_batch`, which must be bit-identical (header
  has the command).
- Generated GLSL can be checked on the Mac with `glslc --target-env=opengl -fshader-stage=vert
  -fauto-map-locations` after prefixing `#version 330 core` and a stub `struct U { vec4 vp; }; uniform U u;`.
- On the TV: no `[gles] ... stays on the CPU` or `GLSL rejected` lines, `[mem]` guest heap stable,
  no `[dsound] audio output stalled` during play, and the picture unchanged.

## Rules

- **The owner watches TV on this box.** Before any `adb shell input keyevent`, check
  `adb shell dumpsys window | grep mCurrentFocus`. Press nothing if another app is in front. In the
  launcher, check which button has focus (uiautomator dump) before pressing DPAD_CENTER. Installing
  restarts the game, and the owner has to navigate back into a match, so batch changes and use
  `setprop` switches for A/B tests where possible.
- The folder is not a git repository. Copy it, or `git init` and commit a baseline, before editing.
- Don't rename the Java package or `CricketActivity` (JNI symbols are bound to it).
- Game files and the translated code come from the owner's own copy of the game. Keep them out of
  anything published.
