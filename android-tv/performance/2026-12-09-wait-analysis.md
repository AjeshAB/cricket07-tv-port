# TCL frame waits — continuation of aea0dd5

Device: <tv-ip>:5555, installed versionCode 8, PID 7728 throughout.
Owner playing a match, reported 720p internal render resolution. No input, lifecycle
command, install, uninstall, data clear, or game-code replacement was performed.
JioSTB offline: no measurements or default renderer changes.

## What blocks

`simpleperf record -p 7728` was denied. The profileable-app route succeeded:
`simpleperf record --app com.cricket07.tvport -e cpu-clock -f 500 --trace-offcpu --duration 20 -g`.
The output is on the TV at `/data/local/tmp/cricket-waits.data`; text reports are
alongside this document. Wchan is hidden (0); run-as reports non-debuggable.

TID 7764 is the game thread (translated game symbols), TID 7765 the GL worker
(gles_exec/driver). Android renamed them Thread-2 and Thread-4.
The two-thread report has 40.515250235 s of weighted CPU + off-CPU time.
Inclusive attribution (overlapping ancestors MUST NOT be added together):

| Attribution | Share of both threads | Weighted seconds / 20 s capture |
|---|---:|---:|
| GL glUnmapBuffer | 22.42% | 9.084 |
| GL PVRSRVEventObjectWait (mostly below unmap) | 18.54% | 7.512 |
| game pthread_cond_wait | 19.39% | 7.857 |
| game queue_flush return address +0x21d7a7 | 18.62% | 7.545 |
| GL eglSwapBuffers | 2.50% | 1.013 |
| GL glMapBufferRange | 2.00% | 0.810 |
| GL pthread_cond_wait | 1.63% | 0.660 |
| game nanosleep | 0.60% | 0.243 |

These are sampled inclusive elapsed attribution, not exact instrumented durations.
Off-CPU DWARF recording is intrusive; do not treat its FPS as an unperturbed baseline.
The installed APK was copied to /tmp and disassembled as Thumb: +0x21d7a6 is
inside the condition wait loop immediately followed by checks for 8 chunks,
0x2000000 bytes and 2 frames. Thus the game is backing up behind the worker;
the dominant worker wait is the PowerVR event/fence path during buffer unmapping,
not presentation vsync. Unmap still waits despite orphaning storage first.
The trace alone does not distinguish retained vs streaming unmaps or prove the
GPU is otherwise idle. A low aggregate utilization number is insufficient.

## CPU and scheduling

First all-thread /proc sample spans uptime 1523.46–1553.41 (~29.95 s), overlapping
profiling overhead. Game: 15.538 CPU s, 5.160 runnable-queue s; worker: 16.887 CPU s,
5.794 runnable-queue s. Game placement snapshots: CPU0/1/2/3 = 3/1/5/1;
worker = 0/0/6/4. Raw per-thread stat and schedstat are retained.

A later lighter 21.62 s window, during the mode-0/8 live experiment, reads only
these two threads and has no concurrent recording:

| TID | CPU s | Runnable delay s | Remaining wall s (approx. blocked) | user/system stat ticks | CPU0/1/2/3 snapshots |
|---|---:|---:|---:|---|---|
| 7764 game | 11.944 | 2.159 | 7.517 | 1131 / 64 | 1 / 2 / 6 / 2 |
| 7765 GL | 12.844 | 3.050 | 5.726 | 1032 / 252 | 7 / 3 / 1 / 0 |

Reads are sequential, so wall residuals are approximate, not exact sleep time.
Placement snapshots are last-CPU observations, not residency percentages.
Capacities 472/472/1024/1024; max kHz 1173000/1173000/1320000/1320000.
The worker can spend many snapshots on little cores. Affinity is a follow-up
experiment, not a justified default; prior shell taskset was denied.

## Live experiments at owner-reported 720p

No inputs or scene control. First two FPS samples discarded after each switch
(the existing glmode cache refreshes every two seconds). Arithmetic means of
remaining ~2-second FPS samples, not whole-window frame/time measurements:

| Window | glmode | Samples | Mean FPS | Range |
|---|---:|---:|---:|---|
| A, 40 s | 0 | 18 | 23.967 | 17.7–29.3 |
| B, 40 s | 64 | 18 | 24.689 | 20.8–35.4 |
| A2, 40 s | 0 | 17 | 28.588 | 21.1–45.0 |
| C0, 30 s | 0 | 13 | 21.715 | 15.0–28.8 |
| C8, 30 s | 8 | 13 | 23.654 | 21.1–27.6 |
| C0 reversal, 30 s | 0 | 13 | 24.600 | 20.7–29.1 |

Reject a benefit claim for both mode 64 (unsynchronized retained mapping) and
mode 8 (direct retained BufferData): scene drift is larger than their apparent
gain. Restored debug.cricket07.glmode=0. Mode 2 remains rejected (known freeze),
mode 16 remains rejected (prior severe slowdown). No additional swap-interval
experiment: interval is 1 in mode 0, existing PowerVR-only bit 32 selects 0;
swap is a small fraction of the observed critical wait and prior reversal did
not support a gain. Increasing queue depth would add latency and would not
remove the worker's underlying fence wait.

## Host pacing audit

vclock_frame returns immediately unless deterministic mode is enabled; Android
normally uses the pause-adjusted monotonic guest clock. timeGetTime reads it;
it does not sleep. Sleep/SleepEx yield for zero milliseconds, otherwise usleep;
the sampled nanosleep contribution above is small. The 60-Hz usleep limiter in
d3d8.c belongs to the headless backend, not GLES. WinMM's millisecond timer sleeps
run on a helper. dsound GetCurrentPosition and cmd_flush(ends_frame) intentionally
park only while backgrounded; do not remove those guards (audio restore/leak
regression). Foreground queue wait was confirmed by the installed instruction
address, rather than inferred from a generic futex stack.

## Changes and verification

- debug.cricket07.waitprof=1: opt-in queue blocked-submission count/time,
  worker starvation time, and peak outstanding frames/chunks/bytes, per 120 frames.
  Original 32 MB / 8 chunk / 2 frame bounds and ownership remain intact.
- debug.cricket07.glprof can now be toggled at frame boundaries, instead of
  being permanently cached at startup. Discard the first reporting window after
  toggling to avoid partial-window attribution.
- Queue ownership test extracts the new diagnostics together with production code.
- All six requested tests passed: vs_batch_equiv (3000 programs/226051 vertices),
  retained_cache, render_queue under ASan/UBSan, audio_pause, android_pause,
  geometry_equiv. Retained-cache simulated 0x505 failures are expected test cases.
- armeabi-v7a APK versionCode 9 / 1.1.1-wait-diagnostics built successfully at
  app/build/outputs/apk/release/app-release.apk. Runtime ABI unchanged; no game-code
  push needed. No install performed, so new counters have not been measured on TV.
- No default rendering/timing behavior changed on Mali or PowerVR.

## Remaining / honest outcome

Root wait chain identified, but no proven wait removal or FPS improvement.
Exact queue depth/block frequency and instrumented swap duration require build 9;
the owner has not yet supplied a safe installation window. Install at most once
per ~10 minutes, check mCurrentFocus, and never end an active match. The owner
must handle launching/resuming. Enable both profiler properties, discard initial
windows, and collect matched scenes. Further work: distinguish retained/stream
unmaps, test a resource-reuse strategy against the fence stall, and measure
capacity-detected big-core affinity before adopting it. Do not remove lifecycle
parking, blindly skip guest Sleep calls, or raise queue limits as a workaround.
No Home/resume or visual-regression interaction was performed during play.
JioSTB remains unmeasured/offline.
