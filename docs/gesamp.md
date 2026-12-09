# gesamp: a GE-load meter for PSP homebrew

The PSP has no hardware counter for Graphics Engine (GE) utilization. uOFW documents none. `gesamp` derives GE load in user mode, without kernel code or raw register reads. It is an optional module of SandstoneProfiler (`profiler/gesamp.h`, `gesamp.c`, `gesamp_wrap.c`).

Status: measured on a PSP-3008 at 333/166 in two runs (GESAMPV builds 1 and 2, 2026-12-05). Build 2 is the release build; its table is below. What to use:

| You want | Use | Accuracy on hardware |
|---|---|---|
| GE cost of a frame, in any situation (starved, fill-bound, mixed) | **replay probe** (`gesamp_request_replay`, or `replay_every`) | +0.15 to +0.91 points of frame time (+0.5 to +1.9% of GE ms), 9 cases, 50 replays |
| A continuous meter when the GE is the bottleneck or lists are baked | `fe` = `busy_pct` | 0 / 99.9 / −1.9 points (idle / saturated / 50% duty) |
| Is a list active at all | `ub` | upper bound; ~97–99% whenever a frame is being built |
| Per-mesh GE share | attribution | **only for geometry-bound draws**; wrong for fill-bound ones (see below) |
| GE time of each pass, and its vertex / fill parts | **pass replay** (`gesamp_request_pass_replay`) | PSP-3008 and PSP-1000 (PROFGE b6): passes within ±0.35 points of frame time (3008), 9 frames; vertex part ×1.00–1.04 of GEBENCH; 1000/1000 replays on both (see [Pass replay](#pass-replay)) |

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

Before replaying, the probe walks every captured list the way the GE will: it follows `sceGuGetMemory` jumps and `CALL`s into sub-lists up to depth 3. It refuses the replay (`GESAMP_REPLAY_UNSAFE`) on a non-CONTINUE SIGNAL anywhere, a backward jump, a jump out of the list, or more than 1M words. A CALLed sub-list has no known end, so a jump in it may go at most 1 MB forward. Until 2026-12-09 every jump in a sub-list was refused, so a baked list with `sceGuClear` in it (which jumps over its vertices) made the frame unreplayable; PROFGE found this in PPSSPP. The wait is a blocking `sceGeDrawSync(0)`: the same commands already completed once in the frame, and without callbacks only a suspending signal could stop them, which the walk rules out. With sprof, the replay runs inside `prof::geDone()`, so on an armed frame sprof's `presentMs` includes the replay time.

### Pass replay

The GE time of each pass (opaque, translucent, shadows, HUD), and how much of it is vertex work and how much is fill.

**Why signals are not enough.** sprof times passes from `sceGuSignal` callbacks. A SIGNAL interrupt fires when the GE command reader *fetches* the SIGNAL, and the reader runs up to ~1.35 ms of fill-bound work ahead of the rasterizer (GESAMPV X1/X2). Every pass boundary is shifted by up to that much, and a CPU-starved pass also counts the time the GE waited for the CPU.

**Prefix replay.** `gesamp_request_pass_replay(reps, flags)` arms the next frame. In `gesamp_frame_end`:
1. the captured lists are walked as for the replay probe. Every SIGNAL with `GU_BEHAVIOR_CONTINUE`, followed by END, whose id is in the pass range (`gesamp_set_pass_ids`, default all; sprof's passes are 0x7000–0x701F) and that sits in a top-level list is a **pass marker**. Signals in CALLed sub-lists do not split passes;
2. segment 0 is everything before the first marker. Segment *i* (i ≥ 1) starts at marker *i*−1 and is named by its id, which is sprof's convention (`sceGuSignal` at the start of a pass);
3. for the replays, every CONTINUE SIGNAL + END of the lists (sub-lists too) becomes NOP NOP, and is put back and read back afterwards (up to 3 tries). The replays run without callbacks, so the signals do nothing there; on a PSP-1000 they broke the cuts (below). For each marker *k*, the marker's two words become FINISH + END instead. `sceGuSignal` puts END right after it, so the list ends there. The lists up to that one are replayed from the start-of-frame context, timed with `sceGeDrawSync(0)` minus the enqueue overhead, and the word is put back at once. The last prefix is the whole frame;
4. each prefix is replayed `reps` times (default 3, at most 8), the minimum is kept, and `pass_ms[i] = prefix_ms[i] − prefix_ms[i−1]`.

Until PROFGE b6 this was done in place, not in a copy (libgu lists hold absolute JUMPs over `sceGuGetMemory` data); since b6 the probes replay copies with those JUMPs moved, see **Copies** below. In the in-place fallback the GE is idle while the word is changed; the word is written through the uncached alias after a D-cache writeback-invalidate of its line, and read back after the probe (`restored`).

**Fill split** (`GESAMP_PASS_FILL`). Every prefix is replayed a second time with a 1×1 scissor at pixel (0,0): a prologue list sets SCISSOR1/2 to 0, and every SCISSOR command in the lists, sub-lists included, is patched to 0 for those replays (at most `GESAMP_MAX_PATCH` = 64 words). Transform, clipping and culling are unchanged, but almost no pixel is written:
- `vtx_ms[i]`: the same prefix difference with the 1×1 scissor. It holds command fetch, vertex fetch, transform, clip and cull, and the scissor reject: the vertex side of the GE;
- `fill_ms[i] = pass_ms[i] − vtx_ms[i]`: rasterization, texturing, blending, depth and the pixel writes.

In every rep the 1×1 replays run first and the full prefixes last, so the frame ends redrawn whole. The 1×1 replays write only pixel (0,0), with the frame's own value.

**Rules and cost.** The rules of the replay probe apply (closed lists, CONTINUE signals, a frame that can be drawn twice). Without a start-of-frame context, every replay starts from the end-of-frame one. The probe costs (markers + 1) × `reps` × (1 + FILL) partial frames of GE time, all inside one `gesamp_frame_end`. It is a probe, not a meter: request it on a key, or every few seconds. A segment with no work can come out a few µs negative.

```c
gesamp_set_pass_ids(0x7000, 0x701F);               /* sprof's pass signals */
gesamp_request_pass_replay(3, GESAMP_PASS_FILL);   /* arms the next frame */
/* ... next frame, after gesamp_frame_end: */
const gesamp_pass_replay *p = gesamp_last_pass_replay();
if (p->status == GESAMP_REPLAY_OK)
    for (unsigned i = 1; i < p->passes; ++i)
        printf("pass %04X: %.3f ms GE (vertex %.3f, fill %.3f)
",
               p->id[i], p->pass_ms[i], p->vtx_ms[i], p->fill_ms[i]);
```

**Copies (since PROFGE b6, 2026-12-10).** Both probes replay fresh copies of the captured top-level lists, each replay at an address no recent replay used: signals NOP NOP and the cut FINISH + END are written in the copy, the `sceGuGetMemory` JUMPs are moved into it, and it is written through the cache and written back. The application's lists are never changed, except the SCISSOR words of CALLed sub-lists for the fill split. Why: on a PSP-3008 (PROFGE b5) a pass replay of a list whose words had just been patched in place ran nothing when the list started on a 64-byte boundary and ignored the cuts when it started 48 bytes in, while unpatched replays of the same list (the frame replay, and PROFGE's own) were right. The copies take 8 × the lists' size (64 KB to 1 MB) from `memalign` during the probe; without it, or for a list that cannot be moved, the probe patches in place as before and says so in `copied`. `GESAMP_PASS_IN_PLACE` and `GESAMP_PASS_COPY_SAME` are research switches.

**Why an in-place replay can come back empty or without cuts: found (2026-12-10).** Measured with GEIP on a PSP-1000 and a PSP-3008; the mechanism comes from our disassembly of `ge.prx` from the retail 6.61 update. `sceGeRestoreContext` restores RADR1/RADR2 by a cached read-modify-write of the word at `radr - 4` in the old list, with a D-cache write-back of that 64-byte line. If the line is in the D-cache with stale contents (gesamp's marker edit went to RAM through the uncached mirror after the line had been cached; the previous `RestoreContext` caches it), the write-back restores the old line and erases the cut. It only hits cuts in the same line as `radr - 4`, which is why it depended on the list's offset (+0/+48) and on history, and why the same cell failed on both models.

| State of the `radr1 - 4` line before RestoreContext | Cut in that line | Result (3 runs) |
|---|---|---|
| stale (cached before the uncached edit) | yes | 0 / 348 correct, cut erased 564 times |
| stale | no | 84 / 84 |
| not stale (as before, or cached after the edit) | yes | all correct |
| stale + `sceKernelDcacheInvalidateRange` of the line before RestoreContext | yes | 72 / 72 |
| stale, but the edit cached + `sceKernelDcacheWritebackRange` | yes | 72 / 72 |

Rule for gesamp:
- Copy replay stays the default (the context's `radr` points into the original, not the copy).
- In place is safe if the edits are cached + `sceKernelDcacheWritebackRange`, or if the lines holding `ctx[+12] - 4` and `ctx[+16] - 4` (RADR1/RADR2 in the saved `SceGeContext`) are invalidated before every `sceGeRestoreContext` (only when the CPU never wrote those lines through the cache).
- Do not mix cached and uncached writes to one display-list line.
- The in-place fallback in `gesamp.c` does not do either yet (no invalidate of the `radr - 4` lines before its `sceGeRestoreContext` calls), so in-place results stay research only.

The PSP-1000 gives the same result (stale line with the cut in it: 1 of 348 correct, 563 erased), so the effect does not depend on the model. An earlier GEIP variant that wrote back and invalidated the buffers before each cell passed everything on both.

**Signals in the replay (PROFGE b2, PSP-1000, 2026-12-09).** Builds 1 and 2 left the frame's signals in the replays. On the PSP-1000 every frame passed except F3c (passes drawn as CALLs, plus a non-pass SIGNAL right before the second marker): the cuts at markers 1 and 2 were ignored and each prefix ran the whole frame (fill pass 2.450 ms against a truth of 1.465; strips and sprites ~0), and one of 143 G3 probes of F3c ended with a word not restored and the image changed, which points at a GE still running after its sync returned. The firmware path that does this is not identified. Since build 3, every replay runs without signals, and after each replay the GE must be idle (`ge_late` counts replays where it went idle within 100 ms; after that the queue is reset with `sceGeBreak` and the status is `GESAMP_REPLAY_RUNAWAY`). The frame replay does the same. `GESAMP_PASS_KEEP_SIGNALS` keeps the old behaviour for research (PROFGE G4).

**Crash hunting.** `gesamp_set_trace(fn)` makes both probes call `fn(what, a, b)` between their GE operations, with the GE idle: `"pass:check"`, `"pass:replay"` (k | mode << 8 | rep << 16, lists) before every replay, `"pass:restore"`, `"pass:done"`, and the frame replay's `"frame:*"` steps. PROFGE b2 writes each one to a file (open, append, close), so the last line on the card names the step that was running. The probe's own small lists (the scissor prologue, the empty list used to measure the enqueue overhead) live in `.bss`; their D-cache lines are written back and invalidated before their uncached writes, so a dirty line can never be written back over them later.

New status codes: `GESAMP_REPLAY_PATCH` (more than 64 scissor words, or a patched word did not read back) and `GESAMP_REPLAY_PASSES` (more than 32 markers).

**Validation: PROFGE** (PSPBench `profge/`, tests G1–G3 of `PROFILER_V2_RESEARCH.md` §11). A frame of 3 passes (fill-bound quads with the clear, 2 px strips, sprites), built fast, CPU-starved, as CALLs with a non-pass signal, and split over two lists; a vertex-bound frame (GEBENCH B geometry ×4) and a fill-bound one (128 px triangles, GEBENCH J16 cells); a frame without markers. Truth: each pass baked alone into a CALL list, timed saturated, also under a 1×1 scissor. G3: 1000 probes, each checked for status, restored words, the same image and the same `sceGeSaveContext` before and after. Build 1 passed its PPSSPP boot check but **powered a PSP-1000 off** during its run, leaving no file (2026-12-09, cause not known yet). Build 2 adds a crash-safe trail file, a choice of test groups at start, and the trace above. GE numbers come only from hardware.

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
| pass replay `reps`, `GESAMP_PASS_FILL` | on request | (markers + 1) × reps × (1 + FILL) partial frames of GE time in one `gesamp_frame_end`. 3 passes, reps 3, FILL: up to 24 partial frames. |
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
