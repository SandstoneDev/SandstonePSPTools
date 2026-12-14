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

## What a real game asked for (capture version 3, 2026-12-15)

A large port's profiling (PSP-3008) found gaps; these calls fill them. They are all optional.

```c
/* 1. the GE time of the frame, from your GE measurement (e.g. gesamp): busy share x frame, and an exact replay */
sprof_ge_time(busy_us, replay_us_or_0);
/* 2. a scene change, between frames: the previous scene's capture is saved if it had >= scene_min_frames (30) */
sprof_scene("cosmic_wall");
/* 3. run-header lines in every capture */
sprof_note("ark_cpu", "333");
/* 4. GE cause breakdown: name your render toggles and give a function that applies one (-1 = normal) */
static const char *const toggles[] = { "noshadow", "notrans", "notex", "tinytex", "nofog", "scissor1" };
sprof_gediag_start(toggles, 6, 30, 2, apply_toggle, NULL);
/* 5. a session log that survives a hang, and a watchdog file */
sprof_log_open("ms0:/.../session.txt", "ms0:/.../WATCH.TXT", 2000, 1000);
sprof_log("scene %s loaded\n", name);
sprof_log_tick(frame_index, "play");   /* between frames */
```

- **CPU/GE accounting with a pipeline.**
  - With `sprof_ge_time` the summary uses the overlap formula, which stays right when the CPU builds frame N
    while the GE draws N−1:
    - CPU work = frame − GE wait − vblank wait;
    - GE busy = your value;
    - overlap = CPU work + GE busy − frame;
    - GE idle = frame − GE busy.
  - Signed arithmetic, clamped at 0. A GE busy up to 5% over the frame counts as the whole frame (measurement
    noise); beyond that the frame is counted as invalid and left out.
  - Checked on a PSP-3008 with a real pipeline (PROFV2 b8): GE-bound and CPU-bound frames are told apart, and the
    overlap equals the shorter side.
  - The summary names the formula it used and how many frames were pipelined (GE done before the list was built;
    flagged by the device).
  - The device's verdict also uses the GE time when it has it.
- **Scenes.**
  - `sprof_scene` saves the previous scene's frames.
  - A scene shorter than `scene_min_frames` is dropped, so it never lands under the next scene's name.
  - `sprof_shutdown` saves what is left (`save_on_shutdown`, default on), so a scene that ends early still has a
    profile.
- **GEDIAG.**
  - The steps run baseline, toggle 0, baseline, toggle 1, …, `frames_per_step` frames each, `rounds` times. Each
    frame is tagged with its step.
  - `summary` gives each toggle's GE time and its delta against the baselines; the first 3 frames of every step are
    dropped (`--gediag-skip`).
  - A toggle named `scissor…` (a 1-pixel scissor) is read as the fill share: about how much of the GE time is
    pixel work.
  - Toggling inside one run can change the game's path (draw counts); compare the draws counter, and trust only
    medians.
- **Session log** (`sprof2_log.c`):
  - an open file's size in the FAT is updated only on close, so a hang loses everything since the open;
  - `sprof_log_tick`, called between frames, appends with one open / write / close every 2 s and rewrites the
    watchdog file every second;
  - `sprof_log_set_busy` postpones writes while the port says USB is active.
- **Heap and run header:**
  - each frame records the free bytes inside the malloc arena, and the capture keeps the run's lowest free space
    and lowest largest free block;
  - the battery is written only with `run_header_battery = 1` (personal data: never publish such a capture).
- **Per draw:** `summary --per draws` divides a zone's hardware counters by a frame counter. For example, the
  cycles and misses of `ge_build` per draw call.
- **Chaining runs on 6.61 + ARK:** a user EBOOT's `sceKernelLoadExec` always fails with 0x80020149 (a port's
  chain runs, 2026-12-15). Use ARK's `sctrlKernelLoadExecVSHMs2` to start the next EBOOT.

## Hardware counters (optional, sprof2_hw.c)

The ALLEGREX counter block (cycles, memory stalls, cache misses, loads, stores), read from user mode through the
counter window of write-table item K3. It needs ARK (kubridge); everything else in sprof2 stays user mode.

```c
#include "sprof2.h"                 /* link sprof2_hw.c (compile it with -G0) and -lpspkubridge */

sprof_init(&cfg);
sprof_hw_config hc;
sprof_hw_default_config(&hc);       /* 8 words per frame, 4 per zone: cycles, stall, I-miss, D-miss */
int state = sprof_hw_attach(&hc);   /* SPROF_HW_WINDOW or SPROF_HW_OFF */

/* in your exit callback (HOME), before sceKernelExitGame: */
sprof_hw_close();
```

- **Window (normal state):**
  - every frame keeps the deltas of 8 counter words (~1.4 µs per snapshot, 2 per frame);
  - every zone keeps cycles, memory stall, I-miss and D-miss (+~0.45 µs per zone);
  - `sprof_hw_zone_counters(0)` turns the per-zone reads off at run time.
- **Health check:**
  - word 0 (the enable) is read every frame;
  - if it was cleared, the frame is flagged invalid and the counters are enabled again once, at the next frame
    boundary.
- **Suspend:**
  - sprof2_hw registers its own power callback and closes the window and stops the counters before a suspend;
  - after the resume it re-opens only if the bus register reads 0 again; otherwise the state goes off, logged.
- **No fallback:** if the window cannot open, the counters are off.
  - The kernel-snapshot fallback (one `kuKernelCall` per frame) was removed after its PSP-1000 run, research
    section 11p.
  - The kernel is called only at attach, close, a re-enable after a failed health check, and suspend/resume.
- **Emulator:** in PPSSPP the state is off, and the capture says why.
- **Kernel accesses:**
  - only those of write-table item K3: the bus register 0xBC000030 (read; bits 8–9 set only if it reads 0;
    restored), and the counter enable (K1);
  - never 0x50, never a write through the window;
  - `tools/hwcheck.py` checks a linked ELF for exactly that (`psp-objdump -d game.elf > game.dis; python
    tools/hwcheck.py game.dis`).

**In `summary`:**
- the state and every transition;
- per-frame medians of the counter words and the memory-stall share of the cycles;
- CPU frames with stall > 40% counted as memory-bound;
- a per-zone table: self values per call, minus the empty-zone and per-sample counter footprints calibrated at
  attach; stall %; D-miss and I-miss per 1,000 cycles.

**Mixed zones:** the counters are global, and the share of calls during which another registered thread changed
state is shown as "mixed".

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
