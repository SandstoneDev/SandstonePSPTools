# gesamp: a GE-load meter for PSP homebrew

The PSP has no hardware counter for Graphics Engine (GE) utilization. It is not in the devkit `profiler.h`, not in SN ProDG Tuner and not in uOFW. `gesamp` derives GE load in user mode, without kernel code or raw register reads. It is an optional module of SandstoneProfiler (`profiler/gesamp.h`, `gesamp.c`, `gesamp_wrap.c`).

Status: measured on a PSP-3008 at 333/166 in two runs (GESAMPV builds 1 and 2, 2026-12-05). Build 2 is the release build; its table is below. What to use:

| You want | Use | Accuracy on hardware |
|---|---|---|
| GE cost of a frame, in any situation (starved, fill-bound, mixed) | **replay probe** (`gesamp_request_replay`, or `replay_every`) | +0.15 to +0.91 points of frame time (+0.5 to +1.9% of GE ms), 9 cases, 50 replays |
| A continuous meter when the GE is the bottleneck or lists are baked | `fe` = `busy_pct` | 0 / 99.9 / −1.9 points (idle / saturated / 50% duty) |
| Is a list active at all | `ub` | upper bound; ~97–99% whenever a frame is being built |
| Per-mesh GE share | attribution | **only for geometry-bound draws**; wrong for fill-bound ones (see below) |

`sh` and `shd` (stall classification plus drain model) are kept for research and are **wrong on hardware**, also after build 2 fixed their timing bug. Build 2: `shd` 88.0 vs truth 15.4 (C3), 0.9 vs 46.4 (C5), 93.1 vs 73.3 (C8). Do not display them as GE load.

## What it measures

A sampler thread polls `sceGeDrawSync(1)` (about 1 kHz at the default 1000 µs period). Sony's and uOFW's state values are:
- 2 = DRAWING: the command front end is ahead of the stall address;
- 3 = STALLING: the front end waits at the stall address;
- 0 = done.

The pspsdk enum names 2 and 3 differently. Ignore those names.

The front end is not the rasterizer. When the CPU feeds the GE in small pieces ("CPU-starved"), the front end sits at the stall address almost all the time while the last primitive is still being drawn. Level 1 then reads about 0% drawing, although the GE is busy. GEBENCH measured 16.9% true busy against 0% drawing / 99.8% stalling. `gesamp` reports four estimators side by side. Only `fe` and `ub` held up on hardware:

| Estimator | Definition | Use |
|---|---|---|
| `fe` = `busy_pct` | drawing | level 1. Exact when lists are baked or the GE is the bottleneck. Reads ~0 when CPU-starved. |
| `sh` | fe + STALLING samples where `sceGeGetCmd(PRIM)` or `sceGeGetCmd(VADDR)` differs from the last draw the CPU exposed | experimental: wrong on hardware |
| `shd` | sh + STALLING samples taken less than *drain* µs after the last exposed primitive | experimental: wrong on hardware |
| `ub` | 100 − done | upper bound: a list is active |

The order is always fe ≤ sh ≤ shd ≤ ub.

**Drain** is how long the GE keeps working after the CPU exposed its last primitive. It is measured from the FINISH callback, and from SIGNAL callbacks when there are any:
- drain = (finish exposure − last primitive exposure) + (FINISH time − finish exposure) − interrupt latency.
- An observation where the GE was already idle at the exposure is *censored*: it only bounds the drain and is not used. The count is reported as `drain_censored`.
- The estimate is an exponential average over the uncensored observations.
- It describes the **last** draw before FINISH or SIGNAL. In a frame whose draws differ a lot in cost (big fill-bound quads followed by small strips), `shd` is weighted towards the draws that end the passes.

**Replay probe**: `gesamp_request_replay()` arms the next frame. The stall wraps capture that frame's display lists. In `gesamp_frame_end`:
1. the GE context saved at the frame's first enqueue is restored;
2. the lists are replayed once with no CPU in the loop and timed with `sceGeDrawSync(0)`;
3. the end-of-frame context is restored.

The result, `gesamp_last_replay()->replay_ms`, is the GE cost of that frame. It is the most exact number here, but only for frames that follow these rules:
- every list is closed with `sceGuFinish`; the probe checks for FINISH, END;
- signals use `GU_BEHAVIOR_CONTINUE`. The probe scans the list and refuses any other behavior, because a suspended list without a callback would hang;
- drawing the frame twice gives the same image: it clears first, and nothing blends onto an uncleared target;
- it adds the frame's GE time once, so use it on demand, not every frame.

Replayed lists run without callbacks (`cbid = -1`). The application's SIGNAL and FINISH handlers do not fire for them.

Before replaying, the probe walks every captured list the way the GE will: it follows `sceGuGetMemory` jumps and `CALL`s into sub-lists up to depth 3. It refuses the replay (`GESAMP_REPLAY_UNSAFE`) on a non-CONTINUE SIGNAL anywhere, a jump out of the list, or more than 1M words. The wait is a blocking `sceGeDrawSync(0)`: the same commands already completed once in the frame, and without callbacks only a suspending signal could stop them, which the walk rules out. With sprof, the replay runs inside `prof::geDone()`, so on an armed frame sprof's `presentMs` includes the replay time.

**Attribution**: register mesh address ranges with `gesamp_add_range`. Every busy sample reads `sceGeGetCmd(BASE)` and `sceGeGetCmd(VADDR)` and adds itself to the range that contains the vertex address. `gesamp_top(out, n)` lists the top N meshes of the last window.

The command shadows follow the **front end**, which fetches up to ~1.35 ms of fill-bound work ahead of the rasterizer (X2 below). While a big fill-bound mesh rasterizes, the shadow already shows the next meshes. Attribution is right for geometry-bound draws (GEBENCH V4: 57–58% sampled, 58.0% truth). It is wrong once fill dominates (A9: 99.2% sampled, 36.3% truth). For per-mesh cost with fill-bound content, time the mesh with the replay probe instead.

## Hardware results (PSP-3008, fw 6.61 ARK, 333/166, GESAMPV build 2, 2026-12-05)

- Truth = the same draws baked into a CALL list and timed saturated, divided by the span's wall time.
- iso = each draw's isolated latency instead.
- RP = the replay probe.
- Source: `examples/gesamp-validate/results/`:
  - `gesamp_log_b1_b2.txt`: the stick log, byte-identical. Build 1 starts at line 1, build 2 at line 29.
  - `gesampv_psp3008_333.png`: build 1 screen.
  - `gesampv_b2_psp3008_333.png`: build 2 screen, all rows green.

| Case | Workload | truth | iso | fe | ub | **RP** | RP − truth | sh | shd |
|---|---|---|---|---|---|---|---|---|---|
| C0 | idle 300 ms | 0 | – | 0.00 | 0.00 | – | – | 0.00 | 0.00 |
| C1 | baked list, saturated | 100 | – | 99.92 | 99.92 | – | – | 99.92 | 99.92 |
| C2 | 4 ms GE / 4 ms CPU | 50.87 | – | 48.94 | 49.27 | – | – | 48.94 | 48.94 |
| C3 | starved: 120 strips, 60 µs CPU between draws | 15.36 | 19.14 | 0.00 | 98.65 | **15.51** | +0.15 | 2.88 | 88.02 |
| C3raw | C3, raw libgu stall pointers | 15.38 | 19.17 | 98.12 | 98.12 | **15.53** | +0.15 | 98.12 | 98.12 |
| C4 | starved, 15 µs between draws | 49.52 | 61.72 | 0.00 | 95.40 | **50.35** | +0.83 | 0.00 | 0.00 |
| C5 | fill-bound starved: 40 quads of 32640 px, 150 µs | 46.44 | 45.25 | 0.00 | 98.26 | **47.07** | +0.63 | 0.93 | 0.93 |
| C5d | C5 with 40 µs | 96.64 | 94.22 | 0.00 | 96.35 | **97.55** | +0.91 | 91.97 | 91.97 |
| C6 | mixed: 8 quads + 80 strips, 40 µs | 35.52 | 40.34 | 5.47 | 97.08 | **36.00** | +0.48 | 5.47 | 5.47 |
| C6s | C6 + a SIGNAL | 35.04 | 39.78 | 4.87 | 97.29 | **35.71** | +0.67 | 4.87 | 4.87 |
| C7 | C3, FINISH exposed 600 µs late | 14.34 | 17.90 | 0.00 | 99.08 | **14.56** | +0.22 | 2.77 | 2.77 |
| C8 | starved, strips and quads alternating | 73.26 | 73.89 | 0.00 | 96.94 | **73.63** | +0.37 | 93.06 | 93.06 |

- **Replay:**
  - It worked in all 9 frame cases: 50 of 50 replays, context restored every time.
  - It reads +0.5…1.9% of GE ms above the baked list, for example 1.289 vs 1.276 ms (C3) and 3.031 vs 2.990 ms (C5).
  - It works without the stall fix (C3raw) and with a SIGNAL in the frame (C6s).
  - Build 1 agreed: +0.20 / +0.49 / +0.59 points in C3 / C5 / C6.
- **Attribution**, small-strip share, sampled vs truth: A9 (saturated) 99.6% vs 36.3%; C8 (starved) 68.3% vs 12.5%.
  Build 1 gave 99.2 and 50.8.
- **Build 2's drain fix worked as a fix; the method still failed.**
  - The fix: the FINISH interrupt fires *inside* the real `sceGeListUpdateStallAddr` call when the GE is idle, so the exposure
    must be recorded before that call. In build 1 the drain came out at ~8.8 ms, about one frame.
  - Drain observations are now physical:
    - C3 spins 60 µs after its last draw, so 28 of 30 frames are correctly censored (GE already idle at FINISH).
    - C8 ends with a big quad, and the drain reads 84 µs (one quad ≈ 73 µs).
  - Yet `shd` still misses by 20–75 points.
  - `sh` in C3 moved from 26.6 (build 1) to 2.9 when only the hook order changed: the command shadows are too
    time-sensitive to classify stalls.
- **Per-draw cost alone vs in a list (X3) is noisy for small draws.**
  - Big quad: 72.8 / 73.2 µs alone vs 74.9 µs in a list (builds 2 / 1).
  - 240-triangle strip: 13.25 / 9.88 µs alone vs 10.63 / 10.66 µs in a list.
  - The empty-list FINISH latency that gets subtracted moved from 8.4 to 12.9 µs between runs.
  - Replay and truth both measure pipelined cost. If tiny isolated draws really cost ~25% more, both read low by that much
    for frames made of tiny draws. Fill-bound draws show no such gap.
- **SIGNAL vs FINISH (X1)**: a list SIGNAL → 24 quads → SIGNAL → FINISH, exposed at once.
  - Build 2: block 1.800 ms, callbacks at 0.038 / **0.543** / 1.883 ms. Build 1: 1.575 ms, 0.033 / **0.313** / 1.654 ms.
  - The SIGNAL interrupt is raised when the front end *fetches* it, up to ~1.3 ms before the preceding primitives finish.
    FINISH is raised at completion.
  - So signal-based per-pass GE times (sprof `gePassMs`) shift fill-heavy work into the next pass. Only the
    first-signal-to-FINISH total is reliable.
- **Front-end lead (X2)**: after a CALL exposed the same block:
  - The front end reached the stall at 0.456 ms (build 2) / 0.223 ms (build 1), with the block done at 1.800 / 1.575 ms.
  - The lead was 1.34 / 1.35 ms in both runs. The command FIFO holds about 18–21 of these quads (~1.35 ms of fill work).
  - Every `sceGeGetCmd` shadow reflects fetch, not execution.

## Build

```make
SANDSTONE_PROFILER = third_party/SandstonePSPTools/profiler/
include $(SANDSTONE_PROFILER)gesamp.mk     # after LIBS, before build.mak
```

`gesamp.mk` adds the include and library paths and `-lsprof`. It also adds the stall-address wraps:

```
-Wl,--wrap=sceGeListUpdateStallAddr -Wl,--wrap=sceGeListEnQueue
-Wl,--wrap=sceGeListEnQueueHead -Wl,-u,__wrap_sceGeListUpdateStallAddr
```

The wraps are not optional for meaningful numbers. ge.prx stores the stall pointer raw in `dl->stall` but compares it with the 29-bit `HW_GE_LISTADDR` (uOFW `src/kd/ge/ge.c`, `sceGeDrawSync`). pspsdk libgu passes uncached (`|0x40000000`) pointers, so without the fix STALLING is never reported and a CPU-starved GE reads 100% drawing. The wrappers pass `stall & 0x1FFFFFFF`, which has the same hardware effect.

`-u` pulls `gesamp_wrap.o` from `libsprof.a` even though libgu comes later on the link line. Remove any wraps of the same three functions that the application defines itself. `gesamp_status()` & `GESAMP_ST_WRAPS` says whether they are linked.

## Use

```c
#include "gesamp.h"

gesamp_config cfg;
gesamp_default_config(&cfg);          /* prio 0x11, 1000 us (~1 kHz, 2.4% CPU), level 1 only */
cfg.replay_every = 60;                /* optional: exact GE ms once a second */
gesamp_start(&cfg);                   /* after sceGuInit */
gesamp_add_range(mesh->verts, mesh->bytes, mesh->name);

/* with SandstoneProfiler (prof::init with ge = true): nothing else. sprof calls
 * gesamp_frame_begin/frame_end and forwards its FINISH/SIGNAL callbacks. */

/* without sprof: */
gesamp_frame_begin();                 /* before the frame's first sceGuStart */
/* ... build lists ... sceGuFinish(); sceGuSync(0, 0); */
gesamp_frame_end();                   /* after the GE sync, before present */
/* and in your GU callbacks: gesamp_note_finish(); gesamp_note_signal(id); */

const gesamp_stats *w = gesamp_window_stats();   /* 60 frames */
const gesamp_replay *r = gesamp_last_replay();
printf("GE front end %.1f%% (list active %.1f%%)  frame GE %.2f ms = %.1f%%\n",
       w->fe_pct, w->ub_pct, r->replay_ms, r->pct);   /* r->status == GESAMP_REPLAY_OK */
gesamp_top_entry top[5];
int n = gesamp_top(top, 5);
```

For any span, not only frames, use `gesamp_snapshot()` before and after, then `gesamp_diff()`.

**On exit, call `gesamp_stop()` before `sceGuTerm()` and `sceKernelExitGame()`.** It ends the polling thread (priority 0x11, above a usual main thread) and removes the hooks. Without it the thread keeps polling the GE while the GU and the game shut down. One port that skipped it was found powered off after exiting; the cause is not proven, but there is no reason to leave the thread running.

```c
gesamp_stop();                        /* before sceGuTerm / sceKernelExitGame, on every exit path */
sceGuTerm();
sceKernelExitGame();
```

## Cost and knobs

| Knob | Default | Effect |
|---|---|---|
| `priority` | 0x11 | It must be above the threads that spin the CPU. Below the main thread (0x30 measured), there were no samples during CPU work and a 50% duty read as 100%. |
| `period_us` | 1000 | Each sample costs **~23 µs of main-thread CPU** (two context switches + the timer; the syscalls alone are 1.3–2 µs). Measured slowdown of a CPU-bound loop: 10.7% at 50–200 µs (the rate saturates at 4.6 kHz), 4.3% at 500 µs (1.9 kHz), 2.2% at 1000 µs (0.98 kHz). Build 1: 11.2 / 4.6 / 2.4%. GE throughput is unaffected (±0.05%). 1 kHz is enough for a 60-frame window (duty 50%: fe 50.0 vs truth 51.1 in both runs). |
| `replay_every` | 0 | Replay probe every N frames. The cost is one extra frame of GE time every N frames. |
| `classify_stalls` | 0 | 1 reads 2 or 3 extra `sceGeGetCmd` per STALLING sample and fills `sh`/`shd`, which are research-only. |
| `attribution` | 0 | 1 reads BASE and VADDR on busy samples. Valid for geometry-bound draws only. |

Each stall update costs the wrap hook a timestamp plus 1–6 uncached list reads. `wrap_cost_us` reports it.

GE side: test-B throughput 22.653 Mtri/s with the sampler off and 22.652 with it on (GEBENCH build 5). CPU side: see `period_us`. The earlier "sampler cost is nil" was true for the GE only.

## Level 3: kernel design (written only, not built)

This design has not been built or run. Kernel code can hang the console, so try it only on a PSP you are prepared to power-cycle. A raw `lw` from 0xBD40xxxx must not be used, because the AwRegA bus clock is gated off while the GE queue is idle; ARK's `kuKernelPeekw` is such a bare load. Only `sceGeGetReg` may be used.

- **What it adds**: `sceGeGetReg` is kernel-only (6.60 NID 0x1FDB4C62; ARK maps the legacy 0xB415364D). Its register indices come from uOFW `g_pAwRegAdr`:
  - 3 EXEC;
  - 5 LISTADDR;
  - 6 STALLADDR;
  - 9 VADR and 10 IADR: the *live* vertex and index fetch pointers, unlike the command shadows `sceGeGetCmd` reads;
  - 20 GEOMETRY_CLOCK.

  Two VADR reads a few µs apart while LISTADDR == STALLADDR tell whether the vertex stage is still advancing on the last primitive. That is a direct "still drawing" test for the starved case, where level 1 can only model it.

  Caveat from X2: this sees the vertex stage, not the rasterizer. A fill-bound quad finishes fetching its 4 vertices in microseconds and then rasterizes for ~74 µs. A continuous, exact meter for fill-bound work may not exist even in kernel mode. The replay probe already gives the exact per-frame cost.
- **Shape**: a tiny kernel PRX (`gesampk.prx`) that exports one syscall:
  - `int gesampk_read(u32 *out /*5 words*/)`, user-visible through a syscall export;
  - it fills EXEC, LISTADDR, STALLADDR, VADR, IADR using `sceGeGetReg` only, inside SuspendIntr / ResumeIntr;
  - user code checks `out` with `pspK1PtrOk`-style validation;
  - nothing is written to any GE register;
  - `gesamp.c` gains a `classify_stalls = 2` mode that calls the syscall on STALLING samples, if the module is loaded.
- **Hardware plan**:
  1. one register per run, with a log breadcrumb before each access;
  2. EXEC first, then LISTADDR and STALLADDR, then VADR;
  3. reboot between runs;
  4. compare against GESAMPV's truth cases.

  Precedent for caution: reading word 0x50 of the 0xBC400000 counter block silently killed a kernel diagnostics thread on a PSP-3000.
- **Risk**: MMIO mistakes hang or crash. Pulling the battery clears them. Nothing here touches flash, IdStorage, NAND, IPL or syscon, so it cannot brick the console.
