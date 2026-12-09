# SandstoneProfiler v2 (prototype)

`profiler/sprof2.h` + `profiler/sprof2.c` are one header and one C file. They record into RAM and write a
capture only when you ask, between frames. `tools/sprof2.py` reads the capture on the PC.

**Status: prototype, validated on hardware.** Every building block was measured on a PSP-3008 first
([research, sections 11a–11c](PROFILER_V2_RESEARCH.md)). The prototype as a whole passed PSPBench PROFV2 on a
PSP-1000 and a PSP-3008 (C8 frame verdicts and pacing, C9/C10 memory and I/O counters exact, C12 self-cost within
its estimate, thread shares within 0.5 points of the run clocks). The v1 profiler (`sprof.hpp`) and `gesamp` stay
as they are.

## What it records

| Module | What | Cost at 333 MHz [measured by PROFCAL] |
|---|---|---|
| frames | begin, list built, GE done, end; vblank count; time in marked waits by kind; a verdict per frame | a few µs per frame |
| zones | main-thread zones with static ids, 12-byte events | ~1.2 µs per zone (2.0 µs cold) |
| waits | `sprof_wait_begin/end` around every blocking call: GE sync, vblank, IO, other | ~2.4 µs per wait pair |
| counters | sum, last or max per frame | an add |
| threads | registered threads' run clocks per frame; the running registered thread from the wait markers | 2.5 µs per thread per frame |
| sampler | a VTimer at a randomized period (±25%) reads the running thread's shadow stack and the open zone | 14–27 µs per sample; 1 kHz ≈ 2.5% CPU |
| hooks | `-finstrument-functions` on the files you choose push/pop a shadow stack, no timestamps | 49 cycles per call pair (98 with several registered threads) |
| itself | calibrated at init: timer; zone (median of 10 run means); wait; hook; sample, both register-only and on a memory workload, which gives the estimate as a range; run clocks. Per frame: zones, waits, samples, hook calls and its own housekeeping | written into every frame |

**Verdict per frame:**
1. **IO** if IO waits take more than 20% of the frame.
2. Otherwise, if the frame fits one vblank (≤ 16.7 ms + 5%): **present** when the vblank wait is over
   0.5 ms, else **balanced**.
3. Otherwise **GE** if GE waits take more than 20% of the frame, else **CPU**.

## Integrate

```c
#include "sprof2.h"            /* link sprof2.c (or libsprof.a); -DSPROF_ENABLE=0 removes every macro */

SPROF_ZONE_DEF(z_update, "update");
SPROF_COUNTER_DEF(c_draws, "draws", SPROF_SUM);

sprof_config cfg;
sprof_default_config(&cfg);
cfg.capture_dir = "ms0:/PSP/GAME/MYAPP";   /* must exist */
cfg.build = BUILD_NUMBER;
cfg.sampler_hz = 1000;                     /* 0 = no sampler */
sprof_init(&cfg);                          /* on the main thread; ~0.2 s of calibration */

for (;;) {
    SPROF_FRAME_BEGIN();
    SPROF_BEGIN(z_update); update(); SPROF_END();
    build_lists();
    SPROF_COUNT(c_draws, draws);
    SPROF_LIST_BUILT();
    SPROF_WAIT_BEGIN(SPROF_WAIT_GE); sceGuSync(0, 0); SPROF_WAIT_END();
    SPROF_GE_DONE();
    SPROF_WAIT_BEGIN(SPROF_WAIT_VBLANK); sceDisplayWaitVblankStart(); SPROF_WAIT_END();
    sceGuSwapBuffers();
    SPROF_FRAME_END();
    if (want_capture) sprof_capture_save();   /* between frames: profNNN.spr */
}
```

**Other threads** (audio, loader):
- call `sprof_thread_register("audio")` first thing in the thread;
- wrap each of its blocking calls in `SPROF_WAIT_BEGIN(SPROF_WAIT_OTHER)` / `SPROF_WAIT_END()`.

A registered thread that blocks without a marker breaks the running-thread tracking.

**Hot functions**: compile only the files you suspect with `-finstrument-functions` and set `sampler_hz`.
- `sprof2.c` defines `__cyg_profile_func_enter/exit`. Remove your own definitions of them.
- Exclude tiny, hot functions (`__attribute__((no_instrument_function))` or
  `-finstrument-functions-exclude-file-list`). An instrumented call costs ~49 cycles.

**Memory and Memory Stick**: link `sprof2_wrap.c` and pass the `--wrap` flags of `sprof2_wrap.mk`
(malloc, free, calloc, realloc, memalign, sceIoOpen/Read/Write/Lseek/Lseek32/Close). Each frame then records
allocations, frees, bytes, live blocks, IO calls, bytes and time. An IO call of a registered thread counts as an
IO wait, so do not also mark it by hand. Remove your own wraps of these functions first.

**A/B runs**: `sprof_sampler_pause(1)` stops the sampler's timer, `(0)` starts it again.

**Spikes**: `cfg.spike_x10 = 20` freezes the recorder when a frame takes more than 2× the median of the
last 32. The capture then holds the frames up to the spike.

## Read a capture

```sh
python tools/sprof2.py summary prof000.spr --warmup 30
python tools/sprof2.py funcs   prof000.spr game.sym --folded stacks.txt   # psp-nm -n game.elf > game.sym
python tools/sprof2.py trace   prof000.spr -o trace.json                  # https://ui.perfetto.dev
python tools/sprof2.py compare b41.spr b42.spr
```

- `summary` reports per zone: calls, inclusive and self time per frame (median, p95), raw and minus the
  profiler's own cost.
- Zones shorter than 5 × the zone cost get no compensated value. Parents carry an uncertainty.
- `funcs` gives the 95% error of every sampled share.

## First port: Uncanny Cat Golf (2026-12-09, wiring only, not yet run on hardware)

The prototype is wired into the public UCG port (`src/runtime`), behind `make SPROF=1` / `SPROF=2`.
- Hooks in `sprof_ucg.hpp`:
  - the main loop is the frame;
  - the vblank wait and the GE sync in `endFrame()` are marked as waits;
  - `render()` and `endFrame()` are zones;
  - the audio mixer thread is registered, and its `sceAudioOutputBlocking` is a marked wait.
- Captures are written between frames: on a spike (2.5 × median), on L+R held for 1 s, and at exit. At most 20
  per session.
- Memory: the game's heap takes everything but 288 KB, so the profiler uses 128 KB of events, 128 KB of samples
  and 512 frames: ~320 KB from the heap.
- The default build is byte-identical with the hooks in place (md5 checked).
- `SPROF=2` instruments all of `main.cpp` (7044 call sites; STL and SDK headers excluded). The capture reports the
  hook calls per frame and their cost.

## Limits of the prototype

- Zones and the frame model live on the main thread only. Other threads give run clocks, waits and samples.
- Timestamps come from `sceKernelGetSystemTimeLow` (1 µs, 564 ns per call). A cheaper source is measured but not
  used yet: `syscall 0x10` returns CP0 Count in user mode, 94 cycles per call (282 ns at 333 MHz), 1 count per CPU
  cycle, on a PSP-1000 and a PSP-3008 ([research, section 6](PROFILER_V2_RESEARCH.md#6-hardware-facts-that-bound-the-design)).
  Count is CPU-busy cycles: it nearly stops while the CPU sleeps, so only compute zones could use it; waits keep
  the system timer.
- A zone's time includes any time a higher-priority thread ran inside it; samples and run clocks do not.
- The sampler's timer tends to fire at the wake of a thread that sleeps in `sceKernelDelayThread`, before that
  thread runs. Raw samples under-count it by 1.3–1.7 points. `summary` corrects this by default: a "nobody"
  sample up to 100 µs before such a wake goes to the waking thread. `--raw` shows the samples as taken.
  Checked on a PSP-1000 and a PSP-3008: all shares within 0.5 points of the run clocks.
- GE time comes from waits; for the GE's own busy time and per-pass time use `gesamp`'s frame replay.
- The verdict thresholds come from the PROFV2 scenarios, not yet from real ports.
- The memory and I/O counters need the wraps; without them those fields read 0 (the heap state is kept).
