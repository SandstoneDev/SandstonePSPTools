# SandstoneProfiler v2: research, metric catalogue and validation plan

Phase 1 of the profiler rework: research only, no code yet. This document asks what a PSP port needs to know about
its performance, what other profilers do, what the PSP hardware lets us measure, and how each number will be
proven on a real console before anyone trusts it.

Tags used throughout, as in PSPBench:
- **[M]**: measured on a real PSP by us (PSPBench, GESAMPV or a port's hardware run).
- **[S]**: from a source: official docs, uOFW, pspsdk, a profiler's own manual or code.
- **[I]**: our inference or estimate. It has to be measured before it is used.
- **[RE]**: read in our disassembly of the kernel modules of the public retail 6.61 update (our own description; no
  firmware code here).

PPSSPP numbers appear nowhere in this document. The emulator answers only yes/no questions, such as "does it
run", "does the converter read the file" or "is an API callable from this context".

## Contents

1. [The question, and the short answer](#1-the-question-and-the-short-answer)
2. [Case study: what a real port needed and could not see](#2-case-study-what-a-real-port-needed-and-could-not-see)
3. [What we have today](#3-what-we-have-today)
4. [Unity Profiler: what to take](#4-unity-profiler-what-to-take)
5. [Other profilers: how they work, and what transfers](#5-other-profilers-how-they-work-and-what-transfers)
6. [Hardware facts that bound the design](#6-hardware-facts-that-bound-the-design)
7. [Hot functions: five ways to find them on a PSP](#7-hot-functions-five-ways-to-find-them-on-a-psp)
8. [Metric catalogue](#8-metric-catalogue)
9. [The profiler's own overhead: measured, recorded, subtracted](#9-the-profilers-own-overhead-measured-recorded-subtracted)
10. [Modular design](#10-modular-design)
11. [Validation benches](#11-validation-benches)
12. [Open questions and risks](#12-open-questions-and-risks)
13. [Sources](#13-sources)

Hardware results so far: [11a. PROFCAL build 1](#11a-profcal-build-1-on-hardware-psp-3008-3303-mhz-2026-12-08), [11b. PROFCAL build 2](#11b-profcal-build-2-on-hardware-psp-3008-2026-12-09-everything-at-220-mhz), [11c. PROFCAL build 3](#11c-profcal-build-3-on-hardware-psp-3008-3303-mhz-2026-12-09).

## 1. The question, and the short answer

A port that runs slowly asks three things:
1. **What is slow?** The frame, a phase, a scene, a spike, a load screen.
2. **Where?** Which zone, then which function inside it, which thread, which GE pass.
3. **Code or hardware?** Is the time spent on work the code chose to do, or is it the hardware's limit: the GE
   fill rate, a DDR miss at 72 cycles, the bus shared with the GE, a 15 ms Memory Stick open?

Today's SandstoneProfiler answers the first question well and the second only down to hand-placed zones. The
third question it answers for the GE alone (gesamp's frame replay). The plan in short:

- **Keep** the frame model (build → GE tail → present), the replay-based GE time and the capture-to-RAM rule.
- **Add a hot-function view that works in user mode**: a shadow call stack kept by `-finstrument-functions` hooks
  on the code you choose, read by a timer interrupt (section 7, option C). It needs no timestamp per call:
  a hook pair costs 49 cycles against 416 for a pair that reads the timer [M PROFCAL b1]. A kernel PC sampler
  (option D) comes later and is optional, behind an owner-approved write table.
- **Add the "code or hardware" evidence**: per-thread CPU time from the kernel's own run clocks, the bus-pressure
  probe (section 8, row 13), the I/O and allocation counters, and the ALLEGREX hardware counters through the
  existing kernel PRX once they are calibrated.
- **Account for ourselves**: every module measures its own cost at startup and per frame, writes it into the
  capture, and the host tools show raw and compensated numbers side by side.
- **Prove every number first**: 20 validation tests in four EBOOTs (section 11), run on a PSP-3008 and a
  PSP-1000.

## 2. Case study: what a real port needed and could not see

A large native 3D port (a Dreamcast-era game rebuilt natively for the PSP) used sprof and gesamp on a PSP-3008
at 333 MHz, 2026-12-08, over nine scenes and about 9,000 frames [M]. The tools gave it the verdict per scene
(for example "CPU 312 ms + GE wait 221 ms of a 562 ms frame; GE by replay 353 ms") and a zone table with less
than 1% unzoned time. They also left gaps. Each gap below is a requirement for v2.

| What the port needed | What happened | v2 requirement |
|---|---|---|
| Which function inside a 110 ms zone (`direct`, 20% of the frame) and a 121 ms zone (`ge_build`) | Zones stop at the level someone placed them. The report could only divide the zone time by the draw count: "about 28 µs per draw" | A hot-function view below the zones (section 7) |
| The GE time of each pass (opaque vs translucent) | Pass times came from SIGNAL callbacks. A SIGNAL fires when the GE *fetches* it, up to 1.3 ms before the work ahead of it is drawn [M GESAMPV]. The per-pass table had to be labelled "±1.3 ms at a pass boundary" | Exact per-pass GE time: the replay of a list prefix (row 9, test G1) |
| How much of the GE time is pixel fill | No pixel counter exists. "Not measured" in the report | A fill/vertex split by A/B replay (row 10). It stays an estimate |
| The lowest free heap during the run | No `mallinfo` counter was wired. "Heap minimum not measured" | Heap watermarks in the memory module (row 15) |
| Code outside any zone (the menu: 11.7% unzoned) | Only an "unzoned" remainder was visible | The sampler shows unzoned time by function |
| Long scenes | The 40,000-event buffer filled at 2,400 frames and split one scene into two files, one written between frames | A flight-recorder ring with a fixed RAM budget and a spike trigger (section 10.4) |
| Median and p95 per scene, warm-up removed, replay frames excluded | Done by a one-off Python script written for this report | Built into the host tools (`profstat.py`, section 10.5) |
| The real clock, ARK settings | The clock loop at exit ran with audio and watchdog threads alive and read 34,056 µs instead of ~30,300. ARK's settings were not logged | An environment block measured at boot with other threads not yet started (row 21) |
| Media Engine wait | It happened in the audio thread, outside the main-thread trace. Only the port's own counters showed it | Per-thread time and waits (row 5, row 17) and an ME lane (row 20) |
| Load time (25–76 s per level) by cause | Zones showed `ge_wait`, `load`, `cnk_plist`. File opens were not counted, although an open costs 15–18 ms [M MSBENCH] | I/O counters: opens, requests, bytes, time (row 19) |

A second port (an open-world map renderer) adds two lessons [M]:
- Its list build ran **2.4 times slower** (11.96 vs 5.01 ms) once the GE drew in parallel with it, because both
  compete for the bus. Zone times alone read that as "the build got slower" and blame the code. A profiler has to
  show bus pressure next to the zone time (row 13).
- Its first profiling builds blamed the GE, but culling on the CPU was the wall: 6.1 ms of culling for 81 draws,
  with the GE stalled 60 of 60 samples waiting for the CPU. The verdict must come from the measurement, never from
  the biggest-looking phase.

An earlier port's tracer taught the overhead rules that stay in force [M]:
- In a 340 s run, logging cost 3,307 Memory Stick writes, 42 s in total, with the worst single write at 1.58 s.
  The whole streaming system cost 44.8 s in the same run.
- A per-instance timer call added whole milliseconds to the phase it measured.

So: no Memory Stick writes during capture, no timestamps per instance, and the profiler's own cost reported.

## 3. What we have today

| Part | What it does | Limits found while reading the code |
|---|---|---|
| `profiler/sprof.cpp` (391 lines) | Frame phases: build, GE tail, present. Main-thread RAII zones with inclusive and self time, depth ≤ 16. GE passes from `sceGuSignal` 0x7000–0x701F. Four fixed counters (draws, triangles, vertices, binds). CPU load from idle-thread clocks. 60-frame summary. On request, a capture of up to 600 frames into 40,000 events of 12 bytes, written once (WPRF v1) | Timestamps from `sceKernelGetSystemTimeLow`: 1 µs resolution, **the cost per call has never been measured**. Averages only, no median or p95 on the device. Main thread only. No call counts per zone. Its own overhead is not recorded. C++17 only, while many ports are C. Events are recorded only during a capture, so a spike before the request is lost |
| `profiler/gesamp.c` | GE polling (`busy_pct`, exact when the GE is the bottleneck), frame replay (+0.15…+0.91 points of the true GE share in 9 of 9 cases), vertex-address attribution (valid for geometry-bound draws only) | Polling costs ~23 µs of CPU per sample, 2.2% at 1 kHz [M]. Per-pass replay does not exist |
| `memory/pspmem.c` | Heap, volatile, scratchpad and VRAM allocator with stats and a trace ring | Covers its own kinds; the newlib heap's free/used/minimum is not reported |
| `prx/sdbg_prx.c` + `lib/sdbg.c` | Crash catcher. Its kernel thread (priority 0x12) also reads the ALLEGREX counter block at 0xBC400000 every 50 ms, as differences between snapshots. It publishes a synchronous reader that the game can call through `kuKernelCall` | 20 words are safe on a PSP-3000; reading word 0x50 silently killed the kernel thread on its first tick [M]. Which register is which (pspsdk order vs PSPTEK order) was never settled by calibration. One `kuKernelCall` costs 124 µs [M MEBENCH], so the synchronous reader is too slow for per-phase use |
| `tools/prof2chrome.py` | WPRF v1 → Chrome/Perfetto JSON: CPU, GE and Frame tracks, counters | Hard limits: 128 zones, 32 passes, 40,000 events, 1 MiB |
| `tools/symbolicate.py` | Crash addresses → functions, from a GNU linker map | Reusable for sampler output |

## 4. Unity Profiler: what to take

Unity's profiler is instrumentation-based. Sources: the Unity 6 manual and script reference, the Profile Analyzer
and Memory Profiler package manuals (section 13). Each row says what Unity does, and what it becomes here.

| Unity feature | How Unity does it [S] | PSP version | Verdict |
|---|---|---|---|
| CPU Usage **Hierarchy** | Merges samples by call path. Columns: Total %, Self %, Calls, GC Alloc, Time ms, Self ms. Self = total minus direct children | Computed on the PC from begin/end events. Calls and Alloc per zone are new columns | **Take** |
| **Raw** and **Inverted** hierarchy | Raw: one row per call path, Calls = 1. Inverted: each marker at the top with its callers below, for "lots of small performance impacts" | `profstat.py --inverted`: callers of a zone, totals across every path that reaches it | **Take** |
| **Timeline** | All threads on one time axis; "Idle" and "Wait for x" samples; flow arrows between threads and jobs | Perfetto tracks per thread, a GE track, flow arrows from a list's submit to its GE execution | **Take** |
| Overhead shown, not hidden | Profiling overhead goes to the "Others" category; `Profiler.CollectGlobalStats` shows the cost of collecting a module's stats; the Memory module lists the profiler's own memory as "Profiler" | A `prof` zone around every profiler housekeeping step; the profiler's RAM as its own memory row; the calibrated per-event cost in the capture header | **Take** |
| `ProfilerMarker` | A struct holding an integer id; only the id goes into the stream (`BeginSample` sends the string); `Begin`/`End` are `[Conditional]`, zero overhead in Release | Static marker ids registered once; macros that compile to nothing with `SPROF_ENABLE=0` | **Take** |
| Marker metadata | Up to three numeric parameters per marker, to relate time to workload | An optional 32-bit argument per zone (object count, vertex count), shown in Perfetto `args` | **Take** (one value, not three) |
| `ProfilerRecorder` | Reads a counter in any build, including Release; a fixed-capacity ring per counter; sum-per-frame or last value | The always-on "lite" tier: frame time, CPU, GE wait, heap, kept in small rings for a HUD or a log line | **Take** |
| `ProfilerCounter` / `ProfilerCounterValue` | Push (`Sample(v)`) or pull (last value at frame end); `ResetToZeroOnFlush` | User counters of kind SUM (reset each frame), LAST and MAX | **Take** |
| Deep Profiling | Injects instrumentation into every script method; docs warn it "uses a lot of memory" and runs "significantly slower"; no numbers | Selective `-finstrument-functions` on files you choose, feeding a shadow stack, no timestamps per call | **Adapt** (section 7) |
| Call stacks for allocations | Full stacks for `GC.Alloc` without deep profiling; fast temporary allocators deliberately not instrumented | Linker-wrapped `malloc`/`free`: count and bytes per frame and per zone, caller `$ra` on request | **Adapt** |
| Memory Profiler snapshots and **diff** | A snapshot is one point in time; compare mode shows A, B and the difference; leak workflow: empty scene → load, play, unload → snapshot again → diff; "Untracked" = what the OS reports minus what Unity knows | A memory snapshot (partitions, heap stats, pspmem kinds, live allocations by caller if tracking is on) at two moments, diffed on the PC; untracked = partition use minus what the heap and pspmem explain | **Take** |
| **Profile Analyzer** | Frame range selection; median, mean, min, max, quartiles, IQR, histogram; top 10 markers on the median frame; Self/Total switch; depth and thread filters; compare two captures (Diff, Diff %, count delta) | `profstat.py`: the same statistics per zone and frame range, and a compare mode for two builds (bN vs bN+1). Median-first, as every report already is | **Take** |
| Frame Debugger | Steps through the frame's rendering events with the render target state and "why this did not batch" | Out of scope for the profiler. The replay probe already walks the frame's lists; a list dump with per-command decoding is a separate debugging tool | **Skip for now** |
| GPU Usage module | Off by default, "high overhead", unsupported on many APIs | The GE is measured by replay and polling (gesamp). Per-draw GE time is not possible for fill-bound work (the command reader runs 1.35 ms ahead) | **Already better covered** |
| FrameTimingManager bottleneck rule | margin = 0.8 × CPU frame time; GPU above the margin and CPU below → GPU-bound; CPU above → CPU-bound; present wait > 0.5 ms with everything below the margin → present-limited; otherwise balanced | The same rule with PSP inputs: CPU active time = frame − GE wait − vblank wait; GE time = replay; present-limited when vblank wait dominates | **Take**, after validation (test C8) |
| Highlights module (Unity 6) | Two lanes: frames where the CPU or the GPU missed the target; CPU active time = longest thread minus its waits | A per-frame verdict track in Perfetto plus a frame-range summary | **Take** |
| "Profile on the target device" | The manual says the best accuracy comes from profiling "on the end platform"; Play mode shares the Editor's thread | Our rule already: numbers only from the PSP | **Same rule** |

## 5. Other profilers: how they work, and what transfers

| Profiler | Mechanism [S] | Event size | Claimed overhead [S] | Own-overhead handling | What we take |
|---|---|---|---|---|---|
| **Tracy** | RAII zones; a pointer to a `static constexpr` source-location struct; `rdtsc`; per-thread lock-free queue of 32-byte items | Zone begin 17 B, end 9 B on the wire | Manual: 2.25 ns per zone (begin + end) | Timer resolution and (v0.9) a measured per-zone "queue delay", shown in the UI, **not subtracted** | Static source-location struct; raw ticks converted later; per-thread buffers; frame marks; thumbnails of the frame |
| **Superluminal** | 8 kHz sampling merged with instrumentation events and context switches | — | Not published | — | Sampling plus a few markers beats instrumenting everything |
| **Optick** | One 24-byte record per zone (start, finish, description pointer), per-thread pools | 24 B | "super-lightweight", no number | — | One record per zone (begin and end in one slot), as sprof already does |
| **Remotery** | Builds a sample tree per thread at record time, sends it over WebSocket | ~100 B per node | Not published | Profiles itself in its viewer | Showing the profiler as one of its own zones |
| **easy_profiler** | Static block descriptors, per-thread chunks of 128 blocks | begin + end + id | ~15 ns per block, 1–2% slowdown on a 3.5 GHz desktop | — | Chunked per-thread storage |
| **microprofile** | One 64-bit log entry per event: 2-bit type, 14-bit timer id, 48-bit tick; per-thread ring; refuses an enter when there is no room left for the matching leaves | 8 B per event | Not published | Counts overflows | Compact packed events; keep a ring balanced by reserving room for pending ends; count drops |
| **Chrome trace / Perfetto** | JSON events B/E/X/C/i/M, flows; Perfetto protobuf with interned names | X = one event per zone | — | — | Emit `X` events (half the size of B/E pairs), counter tracks, thread names, flows; protobuf with interning only if JSON gets too big |
| **gprof (`-pg`)** | `mcount` on each function entry records caller→callee arcs; a timer histogram of the PC at ~100 Hz | 12 B per arc | — | — | Arc counts are exact. The time split assumes every call costs the same; ±1/√n sampling error |
| **pspsdk gprof** (`src/prof/prof.c`) | A 1 kHz VTimer handler bins `gp.pc`, which `__mcount` sets to the **last entered function**, not the interrupted PC | Arc table 12 B per 4 bytes of text + histogram 4 B per 4 bytes | Not measured | — | **Do not use as is**: time after a callee returns is charged to the callee; RAM = 4 × the size of `.text` (a 3 MB program needs 12 MB) [S code + I] |
| **`-finstrument-functions`** | Calls `__cyg_profile_func_enter/exit` around every function, inlined copies included; exclusion by attribute, file list or function list | — | Two calls per function call | — | The hook pair as the source of a shadow call stack (section 7, option C) |
| **Linux perf** | Counting < sampling < tracing in cost; skid with hardware-counter overflow sampling; 99 Hz to avoid lockstep with periodic work | — | — | — | Use a sampling period that is not a multiple of the frame rate; expect blind spots where interrupts are off |
| **Valgrind cachegrind/callgrind** | Simulation: exact instruction counts, a modelled cache | — | 20–100× slower | — | Exact counts make good regression metrics. Not portable to the PSP |
| **PIX, RenderDoc** | GPU timestamp queries; replay of the captured frame several times; per-draw timing unreliable on tiled GPUs, render-pass level is the meaningful unit | — | Replay changes contention | — | Our GE replay is the same idea. Time the GE per list or per pass, never per primitive |
| **Sony Razor** (public material only) | CPU sampling with per-function times plus hardware counters and a GPU side | — | — | — | The combination of sampling and counters is what console teams relied on |
| **SN Tuner for PSP** (public description only) | PC sampling, thread/scheduler events, user markers, frame sync and the CPU counters, on a devkit | — | — | — | Its FAQ: time waiting for the GE shows up only as `<kernel>` samples. Our GE module fills that gap |

Statistics that every sampled number obeys [S gprof manual, binomial error]:
- With k samples landing in a function, its relative error is about 1/√k.
- ±10% at 95% confidence needs ~400 samples in that function.
- At 1 kHz and 30 fps that is 33 samples per frame, so **sampled numbers are per scene, never per frame**.
  A function with 1% of a 60 s run gets ~600 samples, ±8%.

Overhead compensation in the literature (TAU, Malony & Shende 2004) [S]:
- Calibrate an empty start/stop pair in a loop.
- Subtract (descendant events × that cost) from inclusive time, and the zone's own events from its exclusive time.
- Limits: it cannot remove indirect effects such as a polluted cache or lost inlining. Small functions can be
  overcompensated to zero or below. A hot-loop calibration underestimates the cold-cache cost.

Score-P does not compensate. It *filters*: zones that are short and called often are excluded at compile time.
We do both: compensate coarse zones and refuse to instrument tiny ones.

## 6. Hardware facts that bound the design

| Fact | Consequence | Tag |
|---|---|---|
| CP0 **Count** counts CPU cycles, and **`syscall 0x10` returns it in user mode**: syscall codes 0-63 go straight to the interrupt manager's primary table without a mode check, and entry 0x10 is `mfc0 $v0, $9; eret`. 94 cycles per call (282 ns at 333 MHz vs 563 ns for `sceKernelGetSystemTimeLow`; 427 vs 813 ns at 222 MHz), exactly 1 count per CPU cycle, monotonic over 100,000 calls. Count is CPU-busy cycles: in idle the firmware lowers the CPU clock ratio (0xBC200000) around `halt`, so Count barely moves while the CPU sleeps (2.4-2.7 M per second of `sceKernelDelayThread`) | This replaces "no cycle counter in user mode". Compute zones can use Count with a 94-cycle overhead; zones that wait (sleep, sync, I/O) must still use the system timer. Inline `.set noreorder; syscall 0x10; nop` (never in a delay slot; clobbers `$v0 $v1 $t4 $t7 $at`); skip it in PPSSPP, which treats it as an HLE syscall | [M] SCCOUNT on PSP-1000 and PSP-3008; [RE] interruptman and threadman 6.61; [S] uOFW `interruptman/interruptman.c` |
| User code reads time only through syscalls: `sceKernelGetSystemTimeLow` (1 µs, u32), `…Wide` (u64), `sceRtcGetCurrentTick` | Every system-timer timestamp costs a syscall: **`GetSystemTimeLow` 564 ns = 186 cycles** (p99 657 ns), `…Wide` 817 ns, `sceRtcGetCurrentTick` 980 ns, `gettimeofday` 7.3 µs. A plain syscall (`GetThreadId`) is 535 ns | [M] PROFCAL b1, PSP-3008 |
| The ALLEGREX has no hit-under-miss: a D-cache miss stalls the pipeline until the line is filled | A DDR miss is pure stall: 218 ns = 72 cycles at 333 MHz, 71 PLL cycles at every clock | [M] MEMBENCH, MEBENCH (a miss costs the full DDR latency) |
| A separate memory-mapped **profiler block** at 0xBC400000: enable plus counters for system and CPU cycles, four stall classes, sleep, bus access, uncached/cached loads and stores, I-miss, D-miss, D-writeback, COP0/FPU/VFPU instructions | Kernel access only. 32-bit, so the CPU cycle counter wraps every ~12.9 s at 333 MHz | [S] pspsdk `src/debug/profiler.c` (21 registers), uOFW PSPTEK |
| sdbg.prx reads that block every 50 ms on hardware; 20 words are safe; reading word 0x50 killed the reading kernel thread silently on its first tick (PSP-3000) | Use 20 words. The two published register orders disagree by one register: calibrate before labelling | [M] |
| A user thread sampling at 1 kHz costs ~23 µs per sample, mostly two context switches; the rate saturates at ~4.6 kHz | Thread-based samplers cost 2.2% at 1 kHz | [M] GESAMPV |
| `sceKernelDelayThread(n)` for small n sleeps ~220 µs (215–243 µs median); `(0)` is bimodal (7 or ~219 µs) | A sampler thread cannot run faster than ~4.5 kHz | [M] MEBENCH |
| One empty `kuKernelCall` costs 124 µs. Why: ARK's bridge calls `sctrlKernelSetUserLevel` twice per call, and each of those looks up a function by NID and flushes the whole D- and I-cache | Calling a kernel reader through kubridge per zone is impossible; a real syscall export is needed for per-phase counter reads. Besides the time, each call evicts the cache before the next measured window | [M] MEBENCH; [S] ARK-5 `SystemControl/src/kubridge.c`, `sctrl.c` |
| Kernel threads below the game's priority get no CPU during heavy frames: sdbg's counter thread at 0x30 missed exactly the loaded frames | Every sampler runs above the main thread (0x11–0x12) | [M] |
| `sceKernelReferThreadRunStatus` (user mode) returns a thread's `runClocks`, `intrPreemptCount`, `threadPreemptCount`, `waitType`, `waitId` | Per-thread CPU time without instrumentation | [S] pspsdk `pspthreadman.h`; accuracy unmeasured |
| `sceKernelReferSystemStatus` returns idle clocks, `threadSwitchCount`, `comesOutOfIdleCount` | CPU load (already used) and thread switches per frame | [S]; switches unmeasured |
| `sceDisplayGetVcount` counts vblanks | Missed vblanks per frame | [S] |
| A GE SIGNAL interrupt fires when the command reader fetches it; FINISH fires at completion; the reader runs ~1.35 ms ahead | Per-pass GE time from signals is shifted; exact only by replay | [M] GESAMPV |
| The pspsdk VTimer handler runs in interrupt context (pspsdk gprof uses one) | `sceKernelGetSystemTimeLow` works inside it; **`sceKernelGetThreadId` returns 0x80020064 (ILLEGAL_CONTEXT)**, so the handler cannot tell which thread it interrupted. Cost per sample 12.7–25 µs (section 11a) | [S] pspsdk `prof.c`; [M] PROFCAL b1 |
| uOFW's interrupt entry saves the interrupted context into a frame and keeps a pointer to it; EPC is read through the CP0 control registers | A kernel handler can in principle read the interrupted PC from that frame. Offsets must be verified for firmware 6.61 | [S] uOFW `interruptman/start.S` |
| CPU bus contention: with the GE drawing vertices from RAM, CPU RAM work runs at 0.27–0.46 of its solo speed; with vertices in VRAM, CPU VRAM access drops the GE to 0.20–0.26 | Zone times move with GE load. Code changes and contention must be told apart | [M] MEMBENCH |
| PSP-1000 and PSP-3008 run at the same speed at 333 (GEBENCH within 0.34%, memory within 2%); the PSP-1000 has 32 MB, 2 MB VRAM only, ARK "443" = 440 MHz there | Overhead numbers should match on both; memory budgets differ | [M] PSPBench §10 |

### 6.1 The firmware's own thread profiler (retail 6.61)

- Retail 6.61's threadman contains a hardware-counter profiler (per-thread and global modes), switched on only by
  DIP-switch bits at boot (PSPLink's `profmode` used them). In per-thread mode the dispatcher saves and reloads all
  21 counter words, **including 0xBC400050**, on every thread switch and pauses counting during exceptions
  (CP0 control register 25). [RE]; [S] pspsdk `pspthreadman.h`, PSPLink `profmode`
- On a retail console with ARK it is off, measured with read-only kernel access (TPROF, PSP-1000 and PSP-3008):
  `sceKernelReferThreadProfiler/GlobalProfiler` = 0, ctrl 25 = 0, TCB+60 = 0, 0xBC000030 = 0, in the main and a
  second thread, before and after K1 enabled the counters. So it does not distort K1 windows. [M]
- Not used by sprof2: enabling it means the firmware touches 0x50 on every switch. A narrower option (the global-mode
  bits of 0xBC000030 only, then user-mode reads of the counter window) is designed but not approved or run.

## 7. Hot functions: five ways to find them on a PSP

The port's question "which function inside `direct`" needs either a sampler or instrumentation below the zones.

| Option | How | Accuracy | Cost | Mode | Verdict |
|---|---|---|---|---|---|
| **A. pspsdk gprof** (`-pg`) | `mcount` records arcs; a VTimer bins the last entered function | Arcs exact. Self time wrong: charged to the last *entered* function | A full C call on every function entry; RAM 4 × `.text` | user | **Reject** (keep the arc idea) |
| **B. `-finstrument-functions` + timestamps** | Hooks read the timer on every enter and exit | Exact per call, but distorted | Two syscalls per call. 100k calls per frame would cost hundreds of ms | user | **Reject** for hot code |
| **C. Shadow stack + interrupt sampler** | Hooks push/pop the function address on a fixed array (no timer). A 1 kHz VTimer handler (interrupt context) copies the stack top, or the whole stack, into a sample ring | Statistical: ±1/√k per function per scene. Uninstrumented callees (libc, libgu, firmware) are charged to the instrumented caller, which is what a port wants. Time blocked in a wait must be told apart (below) | [M] 49 cycles (148.5 ns) per call pair; empty hooks 28 cycles. Only on the files you choose. Sampler: 12.7–25 µs per sample | user | **Build first** |
| **D. Kernel PC sampler** | A kernel PRX handler on a timer interrupt reads the interrupted thread's saved EPC (and `ra`) from the interrupt context frame | Real PC, any code, no recompilation. Interrupts-disabled regions are blind spots. Syscall time shows as `<kernel>` | No cost per call; per-sample cost unmeasured | kernel | **Later, optional**, after the owner approves its write table |
| **E. Hardware counters per zone** | Read the 0xBC400000 block at zone boundaries through a syscall export of a kernel PRX | Exact counts of misses, stalls, VFPU/FPU instructions per coarse zone | One syscall per read (unmeasured); not usable per function | kernel | **Build after calibration**, coarse zones only |

Details of option C, the main new piece:
- **Hooks.** `__cyg_profile_func_enter(fn, site)` stores `fn` at `stack[depth++]` (bounded, overflow counted);
  `…_exit` decrements. Both are `no_instrument_function`, written as leaf routines without a stack frame.
- **Scope of instrumentation.** Opt-in per file through CFLAGS, with `-finstrument-functions-exclude-file-list`
  for headers of small inline math. A port instruments the module under suspicion, not the whole game.
  GCC instruments inlined copies too, so inline-heavy headers must be excluded or the cost explodes.
- **The sampler.** A VTimer (`sceKernelCreateVTimer` + `sceKernelSetVTimerHandler`) at a period that is not a
  multiple of the frame time (997 µs, as perf uses 99 Hz). The handler copies `depth` entries (cap 32) and the
  current zone id into a sample ring of a few hundred KB.
- **Waits.** When the main thread is blocked (`sceGuSync`, vblank wait, I/O, semaphores), the shadow stack still
  shows the function that called the wait. Two ways to separate it:
  1. `sceKernelGetThreadId()` does **not** work in the handler: it returns 0x80020064 on hardware [M PROFCAL b1];
  2. so threads tell the profiler themselves. Every known wait (GE sync, vblank, I/O, semaphores, `DelayThread`) is
     wrapped in `wait_begin`/`wait_end` markers. A thread that returns from a wait is running, so `wait_end` makes
     it the current thread and pushes the thread it preempted; `wait_begin` pops it back. Under the PSP's strict
     priority scheduling, preemptions nest, so this stack follows the real scheduler for every thread that blocks
     only through marked waits. Threads that are not registered stay invisible: their time is charged to the
     current registered thread, and the per-thread run clocks (row 5) measure that error. PROFCAL b2 tests it (C5b).
  3. Each registered thread has its own shadow stack; the hooks pick it by the stack pointer's range, a few cycles
     more than a single stack (C4, variant m).
- **Output.** Samples → folded stacks (`a;b;c count`) for speedscope or Perfetto flame charts, and a flat
  self/total table by function, symbolized with the linker map.
- **Overhead accounting.** The hook pair cost is calibrated at startup; the number of hook calls per frame is
  counted; the sampler's per-sample cost × rate is reported as a percentage.

Option D needs a kernel PRX that registers an interrupt or timer handler and reads saved context memory. It writes
no hardware register, but it runs in interrupt context in the kernel, where a wrong offset faults the console.
Its write table (registrations, memory reads, the one handler it installs) goes to the owner before any build.

## 8. Metric catalogue

Columns:
- **Mode**: U = user mode, K = needs a kernel PRX.
- **Have**: ✔ exists and validated; ◐ exists, partly validated or partly wired; ✘ missing.
- **Test**: the validation test of section 11 that must pass before the metric is trusted.

Costs marked [I] are estimates to be measured.

| # | Metric | What it answers for a port | How | Mode | Accuracy | Overhead | Have | Test |
|---|---|---|---|---|---|---|---|---|
| 1 | **Frame time and phases**: build, GE tail, vblank/present; median, p95, max | Is the frame on budget, which phase is long, spikes | Timestamps at `beginFrame`, `listBuilt`, `geDone`, `endFrame` | U | 1 µs | 4 timer calls per frame | ✔ (means only) | C1, C8 |
| 2 | **CPU zones**: inclusive, self, calls, optional argument | Which part of the frame code costs what | RAII or begin/end macros, static ids, one 12–16 B record per zone | U | 1 µs ± the calibrated zone cost | [M] 1.17 µs per zone hot (385 cycles), ~2.0 µs with a cold D-cache; sprof's `Scope` 1.58 µs, 1.69 µs while capturing | ◐ (no calls) | C1, C2, C3 |
| 3 | **CPU load** and thread switches per frame | Is the CPU idle at all | `sceKernelReferSystemStatus`: idle clocks, `threadSwitchCount` | U | Idle clocks exact [S]; switches unvalidated | 2 syscalls per frame | ◐ | C7 |
| 4 | **Hot functions** (self and total, by function and call stack) | Which function inside a zone is hot | Shadow stack + VTimer sampler (option C); kernel PC sampler (option D) | U / K | Shares within ±1.6 points of truth at 0.5–4 kHz [M], one function +2.1 points (aliasing, see 11a) | [M] 49 cycles per instrumented call pair; 12.7–25 µs per sample (1.25% CPU at 0.5 kHz, 2.2% at 1 kHz) | ◐ (validated in PROFCAL) | C4, C5, C6, K2 |
| 5 | **Per-thread CPU time**, preemptions | Which thread eats the CPU (audio, loader, ME feeder) | `sceKernelReferThreadRunStatus(tid).runClocks` per registered thread at frame end | U | [M] within 0.4 points of the threads' own timing over 6 s | 3.26 µs per call at 220 MHz | ✘ (validated) | C7 |
| 6 | **Allocations per frame** (count, bytes) and **per zone**; top callers | Hitches from malloc/free; who allocates in the frame | `--wrap=malloc,free,realloc,memalign,calloc`; attributed to the current zone; caller `$ra` optional | U | Exact counts | [I] ~10 instructions per call, more with callers | ✘ | C9 |
| 7 | **GE time of the frame** (replay) | Is the GE the wall, and how much of it is real work | gesamp replay probe | U | +0.15…+0.91 points [M] | One extra GE frame every N frames | ✔ | (GESAMPV b2) |
| 8 | **GE busy share** (polling) | A continuous meter when the GE is the bottleneck | gesamp polling 1 kHz | U | Exact when GE-bound; ~0 when CPU-starved [M] | 23 µs per sample, 2.2% at 1 kHz [M] | ✔ | (GESAMPV b2) |
| 9 | **GE time per pass** | Opaque vs translucent vs shadows vs HUD | Today: SIGNAL to SIGNAL (shifted ≤1.3 ms). New: replay of the list prefix up to each pass marker, with the pass's end turned into FINISH in a copy | U | Signals: ±1.3 ms [M]. Prefix replay: expected as good as frame replay [I] | One extra GE frame per probe | ◐ | G1 |
| 10 | **GE fill vs vertex share** | Is the GE paying for pixels or for vertices | A/B replay: the same lists with the viewport scaled to 1×1 px (vertex cost alone) vs normal | U | [I] estimate; scissor or viewport changes may alter clipping | Two extra GE frames per probe | ✘ | G2 |
| 11 | **GE work counters**: draws, triangles, vertices, texture binds, CLUT loads, matrix uploads, list bytes | Explains the GE time and the list-building CPU time | App-incremented counters; list bytes from the list pointers | U | Exact if wired | ~1 instruction each | ◐ (4 fixed) | C1 |
| 12 | **Bottleneck verdict** per frame and per range | CPU-bound, GE-bound, present-limited, I/O-bound, balanced | Unity's FrameTiming rule with PSP inputs: CPU active = frame − GE wait − vblank wait; GE = replay | U | As good as its inputs | None (host side) | ✘ | C8 |
| 13 | **Bus pressure** (contention) | Is a zone slow because of its code or because the GE, DMA or ME holds the bus | A calibrated probe: ~64 dependent DDR loads (~14 µs) run once per frame at a fixed point, compared with its idle baseline; per-zone the HW memory-stall counter (row 14) | U probe / K counters | [I] direction and a factor, to be checked against MEMBENCH ratios | [I] ~15 µs per frame | ✘ | B1 |
| 14 | **D-cache misses, memory stalls, VFPU/FPU work** per frame or per coarse zone | Is the code memory-bound (misses at 72 cycles each) or compute-bound | The 0xBC400000 block, differences of snapshots, through a syscall export of the kernel PRX | K | Exact counts once each register is identified | One syscall per read [I] | ◐ (read, not calibrated) | K1 |
| 15 | **RAM**: heap used/free/peak/lowest free, largest free block, partition totals, volatile, VRAM, scratchpad | Will it run out; is it fragmenting; does it fit a PSP-1000 | `mallinfo()`, `sceKernelMaxFreeMemSize`, `sceKernelTotalFreeMemSize`, pspmem stats, declared VRAM layout; watermarks per frame | U | Exact | A few syscalls per frame; `mallinfo` cost unmeasured | ◐ (pspmem only) | C9 |
| 16 | **Memory snapshot and diff** | Leaks between two points (level load/unload) | Live allocation table (if tracking) + stats, written on request, diffed on the PC | U | Exact for tracked memory; untracked = partition use − heap − pspmem | RAM for the table | ✘ | C9 |
| 17 | **Thread states, waits, starvation** | Is a worker starved (ready but not running), what is the main thread waiting on | Status and wait type at frame end per registered thread; sampler records the running thread; wait markers | U | [I] snapshot, not continuous | 1 syscall per thread per frame | ✘ | C7 |
| 18 | **Vblank and pacing**: vblank count per frame, missed vblanks, present wait, frame-interval jitter | Stutter, 30/20 fps steps, "work = frame − vsync wait" | `sceDisplayGetVcount` at frame start; time in `sceDisplayWaitVblankStart` | U | Exact counts | 1 syscall per frame | ◐ (`presentMs` only) | C8 |
| 19 | **Memory Stick I/O**: opens, requests, bytes, time, per file; main-thread I/O inside the frame | Load-time causes (opens cost 15–18 ms [M]), hitches from reads in the frame | `--wrap` of `sceIoOpen/Read/Lseek/Close/Getstat/Dopen` and async calls | U | Exact counts; time per call | [I] 2 timer calls per I/O call, negligible next to a 15 ms open | ✘ | C10 |
| 20 | **Media Engine use**: ME busy time, SC wait for ME, jobs per frame | Is the ME doing useful work, does the main CPU wait for it | A shared uncached ring: the ME writes job begin/end with its own Count (core clock); the SC converts with the measured clock ratio; SC waits as zones | U (SC side) / K (ME side) | [I] cycles of the ME clock | Uncached stores (~0.35 µs round trip [M]) | ✘ | K3 |
| 21 | **Clocks and environment**: measured CPU MHz, getter values, model and RAM size, firmware, build, ARK clock profile | Is this run comparable to the last one | Timed dependent loop at boot before other threads start; getters; `sceKernelDevkitVersion`; RAM from free memory | U | ±0.1% [M PSPBench loop] | Once at boot (~30 ms) | ✘ (benches only) | C11 |
| 22 | **Profiler overhead**: per event, per sample, per frame, RAM | Is the profiler changing what it measures | Calibration at init; per-frame counts of events, samples and hook calls; housekeeping as a `prof` zone | U | As good as calibration | The calibration itself (~1 ms at init) | ✘ | C2, C3, C12 |
| 23 | **Frame thumbnail** | Which scene a spike belongs to | DMA a downscaled framebuffer (e.g. 120×68 RGB565, 16 KB) into the capture every N frames or on a spike | U | — | [I] one DMA of 16 KB (~50 µs) | ✘ | C12 |
| 24 | **User counters and markers** (audio underruns, streaming queue depth, objects drawn) | Port-specific causes | `SPROF_COUNTER(id, v)` with kind SUM/LAST/MAX; instant markers | U | Exact | ~1 instruction | ◐ (4 fixed) | C1 |

What the catalogue deliberately leaves out:
- **Battery current and power.** It is not a performance metric for a port, and battery figures are never
  published. If logged for research, they stay in private logs.
- **Per-draw GE time.** The command reader runs 1.35 ms ahead of the rasterizer [M]; per-draw numbers would be
  wrong for fill-bound work. Per-pass prefix replay is the finest reliable grain.
- **A continuous exact GE meter for CPU-starved frames.** Polling cannot do it [M]; even the kernel VADR read
  sees the vertex stage, not the rasterizer.

## 9. The profiler's own overhead: measured, recorded, subtracted

Rule: every module knows its cost, writes it into the capture, and the host tools show raw and compensated numbers.

1. **Calibration at `init`** (about 1 ms, before the first frame, written to the capture header):
   - `t_timer`: cost of one timestamp syscall, from 1,000 back-to-back calls;
   - `t_res`: the smallest non-zero difference of two timestamps;
   - `c_zone`: cost of one empty zone (begin + end) measured inside an outer zone, hot cache;
   - `c_hook`: cost of one shadow-stack enter/exit pair;
   - `c_counter`, `c_alloc_wrap`, `c_io_wrap`: one call each, hot cache.
2. **Counts per frame**: zones recorded, hook calls, samples taken, wrapped mallocs and I/O calls. These are cheap
   counters (one add each).
3. **Housekeeping as zones**: summary publishing, ring management, the overlay, the replay probe, the bus probe
   and the capture write each run inside a `prof` zone, so they appear in the trace and in the frame, as Unity
   does with "Others" and `Profiler.CollectGlobalStats`.
4. **Compensation on the PC**, not on the device:
   - zone inclusive time −= (descendant zones × `c_zone`) + (descendant hook calls × `c_hook`);
   - frame time is reported both raw and "minus profiler" (all counted events × their cost + housekeeping zones);
   - a zone whose median is below 10 × `c_zone` is marked "below resolution" and its compensated time is not shown;
   - sampler time is reported as `samples × c_sample`; samples landing inside the profiler's own code are
     counted as profiler time.
5. **Honesty limit**: compensation removes only the direct cost. Cold caches, lost inlining and extra code size
   are not compensated. The only full answer is an A/B run with the profiler off; test C12 does exactly that and
   compares the A/B difference with what the profiler says it cost. The design target is ≤ 2% of the frame at
   the default settings, and the reported overhead within ±20% of the A/B difference [I].
6. **RAM**: the profiler's buffers are a row in the memory report (as Unity's "Profiler" memory category).

## 10. Modular design

### 10.1 Rules

- **Opt-in modules.** Each module has its own compile switch and its own runtime enable. A module that is compiled
  out costs nothing: its macros expand to `((void)0)` and its code is not linked.
- **Measure one thing alone.** A module can run with all others off, so its own overhead can be measured in
  isolation (the validation tests do this).
- **One-file integration.** One header, `sandstone_prof.h`, with a C API and a C++ RAII wrapper, plus one source
  file (or `libsprof.a`). The GE wraps stay in `gesamp.mk`. Existing `sprof.hpp` code keeps compiling through a
  thin compatibility layer.
- **Capture to RAM, one write.** No module writes to the Memory Stick during a capture. The capture is written
  once, between frames, on request or on exit, and the file is closed right after (FAT commits on close).
- **Single writer per buffer.** The main thread writes its ring; every other registered thread has its own ring;
  interrupt handlers write only to their own sample ring. No locks.
- **Samplers above the game.** Sampler threads and the kernel reader run at priority 0x11–0x12, above the main
  thread (lesson: at 0x30 they missed the heavy frames).

### 10.2 Modules

| Module | Switch | Contents | Depends on |
|---|---|---|---|
| core | `SPROF_ENABLE` | Frame phases, zones, user counters and markers, calibration, capture ring, file writer, environment block | — |
| lite | `SPROF_LITE` | Always-on rings of frame, CPU, GE wait, heap for a HUD or a log line every N seconds, even in release-candidate builds | core |
| threads | `SPROF_THREADS` | Per-thread rings for registered threads, run clocks, wait states, switch counts | core |
| sampler | `SPROF_SAMPLER` | Shadow-stack hooks + VTimer sampler (option C) | core |
| ge | `SPROF_GE` | Passes, gesamp polling and replay, prefix replay, fill/vertex probe | core, gesamp.mk wraps |
| mem | `SPROF_MEM` | Heap and partition stats, watermarks, malloc wraps, snapshots | core |
| io | `SPROF_IO` | sceIo wraps, per-file table | core |
| bus | `SPROF_BUS` | The bus-pressure probe | core |
| hw | `SPROF_HWCOUNTERS` | ALLEGREX counter block through the kernel PRX | core, kernel PRX |
| ksampler | `SPROF_KSAMPLER` | Kernel PC sampler (option D) | core, kernel PRX, owner approval |
| me | `SPROF_ME` | ME job lane through a shared uncached ring | core, the port's ME runtime |
| overlay | `SPROF_OVERLAY` | Text HUD; its own zone, off for clean numbers | lite |

### 10.3 API sketch (C, with C++ wrappers)

```c
#include "sandstone_prof.h"

SPROF_ZONE_DEFINE(z_update, "update");          /* static {name, file, line} record, id assigned at first use */

sprof_init(&cfg);                               /* calibrates, writes the environment block */
for (;;) {
    sprof_frame_begin();
    SPROF_ZONE(z_update) { update_game(); }     /* C: begin/end around a block; C++: SPROF_SCOPE(z_update) */
    SPROF_COUNT(SPROF_DRAWS, n);
    sprof_list_built(); /* ... */ sprof_ge_done();
    sprof_frame_end();
}
sprof_capture_request(600);                     /* or the flight recorder's spike trigger */
sprof_capture_save();                           /* between frames: one open, one write, one close */
```

### 10.4 Capture format (WPRF v2)

- A header: magic, version, build number, environment block (measured MHz, getters, model, RAM, firmware),
  the calibration results of section 9, the module mask.
- Tagged chunks, so modules add data without breaking old readers: zone table, events, counters, samples
  (folded or raw stacks), threads, GE passes, memory snapshot, I/O table, thumbnails, dropped-event counts.
- **Flight recorder**: the main ring keeps the last N frames (RAM budget fixed by the port, for example 512 KB).
  A trigger freezes it on a spike (frame > k × median) or on a button combination; the write happens at the next
  frame boundary. Overflow drops the newest events and counts the drop, never flushes in the frame.
- Events: 12 bytes as today, or 8 bytes packed (16-bit id + flags, 24-bit start and 24-bit duration in µs
  relative to the frame start, with an escape for long zones), to be decided after test C2 measures what the
  packing costs on the device.

### 10.5 Host tools

| Tool | Output |
|---|---|
| `prof2chrome.py` v2 | Perfetto JSON with `X` events, one track per thread, a GE track, counter tracks, flow arrows from list submit to GE pass, a verdict track, thumbnails as instant events |
| `profstat.py` (new) | Profile-Analyzer-style statistics: frame range or scene, warm-up removed, replay frames excluded; median, mean, p95, max, IQR per zone and phase; self/total; calls; alloc; inverted view; top N; the verdict; **compare two captures** (bN vs bN+1) with diff and diff %; raw and compensated columns |
| `profsamples.py` (new, or a mode of `symbolicate.py`) | Folded stacks for speedscope/Perfetto, a flat function table with ±1/√k error bars |
| `profmem.py` (new) | Memory snapshot diff, untracked memory, top allocators |

## 11. Validation benches

Every metric is proven on hardware before it is trusted. The tests below are grouped into four EBOOTs, so
that user-mode tests never wait for kernel approval. Each EBOOT gets an `ICON0.PNG` generated by its own
`make_icons.py` (the PSPBench style, one per bench), and an XMB title with the build number:
"PROFCAL bN - profiler calibration", "PROFGE bN - GE pass timing", "PROFBUS bN - bus pressure probe",
"PROFK bN - kernel counters and PC sampler". Each writes one log at the end (one write, one close), shows its
table on screen, saves a screenshot on SELECT, and logs the measured CPU clock and the model. All four run on the
PSP-3008 and the PSP-1000 at 333; overhead tests also at ARK "443".

"Truth" is always a measurement the profiler does not take part in: a timed `addu` chain of known cycles
(5 cycles per iteration, PSPBench's clock loop), an outer timer around a whole workload with the profiler off,
or a baked GE list timed saturated (GESAMPV's method).

### PROFCAL (user mode)

| Test | What it proves | Workload and truth | Pass criterion |
|---|---|---|---|
| **C1** Timer and counters | Cost and resolution of `GetSystemTimeLow`, `…Wide`, `sceRtcGetCurrentTick`; counter macros | 100k calls each, timed by the clock loop | Report cycles per call; resolution = 1 µs; monotonic |
| **C2** Zone cost | Cost of one empty zone (C, C++, nested), hot and cold cache; 8- vs 12-byte packing | 10k zones in a loop vs the same loop without them | Report `c_zone`; the init calibration agrees within ±10% |
| **C3** Compensation | Compensated inclusive times match the truth | Call tree with leaves of known cost (1, 10, 100 µs addu chains) × known counts; outer time with the profiler off | Compensated within ±2% for zones ≥ 10 × `c_zone`; the "below resolution" flag set below that |
| **C4** Hook cost | `-finstrument-functions` shadow-stack hooks per call pair | Tiny functions called 1M times, instrumented vs not | Report `c_hook`; the init calibration agrees within ±10% |
| **C5** Sampler accuracy and cost | Shadow-stack sampling gives the right shares; what a VTimer handler costs; whether `sceKernelGetThreadId` works in its context | Functions with fixed shares 50/30/15/5% plus a library call inside one, 10 s; a second thread with a known share; a blocked wait of known length; rates 0.5/1/2/4 kHz | Shares within ±1/√k (95%); waits attributed to "wait", not to the caller; per-sample cost reported and matched by the CPU-loop slowdown |
| **C6** Sampler vs zones | The sampled function table against zones placed around the same functions | The C5 workload | The top-5 functions agree with the known shares |
| **C7** Threads | `runClocks`, preemption and switch counts | Two threads with a 70/30 CPU split by busy loops and delays; a starved low-priority thread | Run clocks within ±1% of the split; the starved thread shows READY without run time; cost per call reported |
| **C8** Pacing and verdict | Vcount deltas, missed vblanks, present wait; the classifier | Frames alternating 14 / 18 / 35 ms of CPU work at 60 Hz; GE-bound frames from GESAMPV's cases; idle frames | Exact missed-vblank counts; verdict correct on every scripted frame class |
| **C9** Memory | Heap stats, watermarks, malloc wraps, snapshot diff | Known allocation pattern, a deliberate leak of N blocks, a fragmentation pattern | Counts and bytes exact; the leak appears in the diff; largest block matches `sceKernelMaxFreeMemSize`; wrap cost reported |
| **C10** I/O | I/O counters and per-file table | N opens, reads of known sizes, seeks, an async read | Exact counts and bytes; time per open matches MSBENCH (15–18 ms); wrap cost < 1% of an open |
| **C11** Environment block | Measured clock vs getters, model, RAM | Boot probe with no other threads; repeat with a busy thread running | Within ±0.3% of the PSPBench loop; the busy-thread case is detected and flagged |
| **C12** End to end | Total overhead at default settings, A/B | A synthetic game frame: 200 zones, 20 counters, 3 GE passes, sampler 1 kHz, memory and I/O modules on; the same frame with `SPROF_ENABLE=0` | Overhead ≤ 2% of the frame [target]; the profiler's own estimate within ±20% of the A/B difference; capture write time and size reported; thumbnails readable |

### PROFGE (user mode)

| Test | What it proves | Workload and truth | Pass criterion |
|---|---|---|---|
| **G1** Per-pass GE time | Prefix replay gives exact pass times; signals are shifted | A frame of 3 passes: fill-bound quads, then small strips, then sprites; each pass baked alone and timed saturated as truth | Prefix replay within the frame replay's error (+0.15…+0.91 points); the signal method shows the expected shift |
| **G2** Fill vs vertex split | The 1×1 viewport replay isolates vertex cost | Fill-bound, vertex-bound and mixed frames from GESAMPV and GEBENCH (J16, B) | The vertex part within ±10% of GEBENCH's known per-vertex costs; same image after restore |
| **G3** Replay safety | Replays never hang and always restore | 1,000 replays across every case, including signals and CALL lists | 1,000 of 1,000 OK; context restored each time |

### PROFBUS (user mode)

| Test | What it proves | Workload and truth | Pass criterion |
|---|---|---|---|
| **B1** Bus-pressure probe | The once-per-frame probe tracks real contention | The probe alongside MEMBENCH's contention loads: GE with RAM vertices, GE with VRAM vertices, fill-bound GE, DMAC RAM→VRAM, idle | Probe slowdown ranks the loads in MEMBENCH's order; its factor within ±15% of MEMBENCH's CPU ratios; probe cost reported |
| **B2** Miss-cost estimate in user mode | How far an A/B "cache-cold vs cache-warm" probe explains a zone's time | Pointer-chase and streaming kernels of known miss counts | Estimated misses within ±10% of the known count (truth from the workload's construction) |

### PROFK (kernel; built only after the owner approves the write table)

| Test | What it proves | Workload and truth | Pass criterion |
|---|---|---|---|
| **K1** Counter identification | Which of the 20 registers counts what; settles the pspsdk vs PSPTEK order | Known loads: N L1 hits, N DDR misses (pointer chase), N uncached loads and stores, N VFPU and FPU instructions, sleep, idle; each alone | Each register moves only under its load, by the expected amount (±2%); read cost through a syscall export measured |
| **K2** Kernel PC sampler | Reading the interrupted EPC from the context frame on firmware 6.61 | Hot loops at known addresses with known shares; a syscall-heavy loop; an interrupts-disabled region | Shares within ±1/√k; syscall time reported as `<kernel>`; no fault in 10 minutes; per-sample cost reported |
| **K3** ME lane | ME timestamps from its own Count, converted on the SC | Jobs of known length on the ME (reusing MEBENCH's loader) | Durations within ±1% of the ME-side truth; SC wait time correct |

Write table for PROFK, to be finalised and sent for approval before K1 is built:
- **K1**: the single PROFEN write at 0xBC400000 that sdbg.prx already performs; reads of words 0x00–0x4C only;
  never 0x50.
- **K2**: no hardware register writes; it registers one handler through the firmware's own API and reads kernel
  memory of the interrupt context.
- **K3**: none beyond what MEBENCH's approved loader already does.
- Nothing touches flash, NAND, IdStorage, IPL or syscon.

## 11a. PROFCAL build 1 on hardware (PSP-3008, 330.3 MHz, 2026-12-08)

The first bench ran C1, C2, C4 and C5 on a PSP-3008 (fw 6.61, ARK). It was launched with R held, so the clock
stayed at 333 and C1 at 222 did not run. Log: PSPBench `results/profcal/profcal_log_psp3008_b1.txt`, with the
8 screenshots next to it. [M] unless marked.

**C1 time sources** (ns per call, p50 / p99 over 1500 batches; cycles at p50):

| Source | p50 ns | p99 ns | cycles | back-to-back reads |
|---|---|---|---|---|
| empty function call (reference) | 30.2 | 35.2 | 10 | — |
| `sceKernelGetThreadId` (a short syscall, reference) | 535 | 623 | 177 | — |
| **`sceKernelGetSystemTimeLow`** | **564** | 657 | **186** | 1 µs steps, 32% of reads repeat the value, 0 backwards, max step 67 µs |
| `sceKernelGetSystemTimeWide` | 817 | 944 | 270 | step 2 µs at p50, max 66 µs |
| `sceKernelGetSystemTime` | 836 | 967 | 276 | as Wide |
| `sceRtcGetCurrentTick` | 980 | 1133 | 324 | as Wide |
| `sceKernelLibcClock` | 1074 | 1231 | 355 | as Wide |
| `sceKernelLibcGettimeofday` | 7328 | 7609 | 2421 | 8 µs steps |

- A syscall costs ~530 ns of entry and exit; `GetSystemTimeLow` adds ~30 ns of work. No user-mode time source
  is cheaper. CP0 Count has no user-mode syscall (uOFW exports its readers only to the kernel).
- No source ever went backwards in 100,000 reads. The largest gap between two consecutive reads, 63–75 µs, is an
  interrupt (vblank or system work) landing between them; any zone can absorb one such gap.
- `Low` and the low 32 bits of `Wide` read back to back differed by up to 27 µs, the same interrupt effect.
- Verdict: **use `GetSystemTimeLow`** and extend it to 64 bits in software at frame boundaries (it wraps every
  71 minutes). `gettimeofday` is 13 times dearer.

**C2 zone cost** (ns per zone, p50 of 101 repeats of 2000 zones; the 1 ms init calibration agreed within 0.3%
in every row):

| Variant | ns | cycles |
|---|---|---|
| two timer reads, nothing else | 1104 | 365 |
| minimal C zone, 12-byte record | 1166 | 385 |
| minimal C zone, 8-byte packed record | 1166 | 385 |
| 4 nested zones, per zone | 1160 | 383 |
| zone after a full D-cache writeback + invalidate | 1995 | 659 |
| sprof `prof::Scope` (today's profiler), no capture | 1580 | 522 |
| sprof `prof::Scope` with a capture running | 1690 | 558 |

- A zone is its two syscalls plus ~60 ns. Packing the record into 8 bytes saves memory and no time.
- A cold zone costs 1.7× a hot one. The init calibration measures the hot cost, so compensation must use the
  cold figure for zones that run rarely.
- Today's `Scope` costs 36% more than the minimal zone (its 64-bit accumulators and checks), 45% more while
  capturing. v2 keeps accumulation on the PC.
- **Budget**: 200 zones per frame cost 0.23 ms (1.4% of a 16.7 ms frame), 1000 zones 1.2–2.0 ms. Instrument
  phases and passes, never instances.

**C4 hook cost** (ns per call of a tiny function, p50 of 31 repeats; pair = minus the plain call):

| Variant | per call | hook pair | cycles |
|---|---|---|---|
| plain (no instrumentation) | 36.2 | — | — |
| empty hooks | 121.4 | 85.2 | 28 |
| **shadow-stack hooks** | 184.7 | **148.5** | **49** |
| timestamp hooks (two `GetSystemTimeLow`) | 1295.8 | 1259.6 | 416 |

- The shadow stack is 8.5× cheaper than timing every call, and the init calibration agreed within 0.3%.
- An instrumented tiny function still costs 5× its plain call. Exclude tiny, hot functions (math, accessors) from
  instrumentation; that is what the opt-in-per-file rule is for.
- The depth returned to 0 after 3.1M calls with 0 overflows.

**C5 shadow-stack sampler** (VTimer handler copying the top 4 entries; workload with known shares):

| Period | samples | cost per sample | CPU | late p50 / max | worst share error |
|---|---|---|---|---|---|
| 1999 µs | 1882 | 25.0 µs | 1.25% | 7 / 56 µs | 0.23 points |
| 997 µs | 3811 | 22.0 µs | 2.21% | 7 / 89 µs | **fD +2.10 points** (6.93 vs 4.83%) |
| 499 µs | 7693 | 16.0 µs | 3.20% | 4 / 57 µs | fA_inner −0.64, fD +0.80 |
| 251 µs | 15593 | 12.7 µs | 5.05% | 2 / 62 µs | fD +0.92, fB −0.77 |

- **Accuracy is good**: every share within ±1.6 points except fD, a 60 µs function at the end of each ~1.26 ms
  round. Its excess (6σ at 997 µs) points to aliasing: with a fixed period, the samples lock to a phase of the
  round (1.26 ms / 0.997 ms ≈ 5/4). [I] A randomized period removes it; PROFCAL b2 tests a jittered period.
- **A sample is not cheap**: 12.7–25 µs, about what gesamp's thread sampler pays (23 µs). The cost per sample
  falls as the rate rises, so part of it is not the handler itself. [I] Cache refill after each interrupt is the
  suspect; b2 separates a register-only workload from a memory workload and times the handler body.
- Inclusive shares (fA with fA_inner inside) were within 1.3 points. Library code (memset inside fC) was charged
  to its instrumented caller, as designed.
- **Part 2 (second thread, blocking waits) failed as a thread test**: `sceKernelGetThreadId` returned 0x80020064
  in all 6018 handler calls. `sceKernelGetSystemTimeLow` returned sane values in all of them. The wait flag
  worked: 51.26% of samples against 47.66% of time in the wait (+3.6 points, 5.6σ: likely the same aliasing,
  with the worker's 10 ms cycle). The truth split of that run: worker 33.9%, idle 38.4%, main CPU 27.7%.
- Consequence for the design: per-thread attribution uses wait markers and a current-thread stack (section 7),
  validated by b2.

**PROFCAL build 2** (built, not yet on hardware) reruns C1 (at 333 and 222: launch without R), C2 and C4 (plus
variant m, per-thread stacks: 71 cycles per pair in PPSSPP, a boolean check only), and adds:
- C3 compensation on a call tree of known cost;
- C5 with fixed vs randomized periods, a register-only workload and the handler's own time;
- C5 part 2 with wait markers instead of `GetThreadId`, with C7 (thread run clocks and the cost of the status calls)
  over the same window;
- C9 allocation counters, C10 I/O counters (reads only), C11 the clock probe alone and disturbed.

C6 (sampler vs zones in real code), C8 (pacing and the verdict, needs GE frames) and C12 (end-to-end A/B of a
profiler prototype) wait for the v2 prototype.

## 11b. PROFCAL build 2 on hardware (PSP-3008, 2026-12-09): everything at 220 MHz

**The clock never reached 333.** ARK's CPU clock was on "default", the PSP booted at 222/111 (measured
220.3 MHz), and `scePowerSetClockFrequency(333, 333, 166)` returned 0 and changed nothing: 219.0 MHz, getters
222/111, the same after "back to 333". So every b2 figure is at ~220 MHz. Cycle counts match b1 (timer read 179
vs 186 cycles, shadow hook pair 49.2 vs 49.0), the ns figures are 1.5× b1's. [M] Lesson: a profiler and every
bench must compare the measured clock with the one it asked for and say so when the request was ignored; PROFCAL
b3 does. Log: PSPBench `results/profcal/profcal_log_psp3008_b2.txt`, 11 screenshots next to it.

**C1 at 220 MHz** (p50): `GetSystemTimeLow` 818 ns = 179 cycles, `GetThreadId` 804 ns, `…Wide` 1195 ns,
`sceRtcGetCurrentTick` 1434 ns, `gettimeofday` 11.0 µs. In cycles the same as at 330 MHz: a syscall costs a
fixed ~175 cycles. No step backwards; the longest gap between two reads grew to 91–140 µs.

**C3 compensation works for real zones** (220 MHz; c_zone 1.870 µs from the quick calibration, c_inner 0.879 µs):

| Zone | truth µs | raw | compensated |
|---|---|---|---|
| root (64 zones below) | 266.6 | +45.9% | **+0.7%** |
| L100 | 177.7 | +1.0% | +0.5% |
| L10 | 17.9 | +4.7% | −0.2% |
| L1 | 1.86 | +39.7% | −7.5% |
| M (50 empty zones below, 1.15 µs of own work) | 1.15 | +8278% | +71% (0.82 µs off) |

- The A/B overhead of the whole tree, 123.6 µs, was predicted as 65 × c_zone = 121.6 µs (−1.6%).
- Two limits, both expected:
  - a zone shorter than about 2 × c_zone (L1) keeps a ~0.13 µs error: flag it, do not show it compensated;
  - a parent with many children inherits n × (calibration error): 50 children × 0.016 µs = 0.8 µs. The host
    tools must carry an uncertainty of n_desc × the spread of c_zone and grey out a compensated self time below it.

**C4**: the per-thread shadow stacks of b2 cost 105 cycles per pair, against 49 for one stack (and 398 for
timestamp hooks). The stack-pointer scan runs on both enter and exit. b3 checks the tracked current thread first.

**C5 part 1: the randomized period removes the aliasing.** Worst share error, points:

| Period | fixed | jittered ±25% |
|---|---|---|
| 1999 µs | 0.55 | 1.28 |
| 997 µs | **4.13** | 1.22 |
| 499 µs | 2.20 | 0.96 |
| 251 µs | 1.84 | 1.18 |

At 997 µs the fixed period read fA_inner 12.2% (truth 9.7%) and fC 22.1% (17.9%). Jittered: within 1.3 points at
every rate, so **v2 samples with a randomized period**.

**C5: what a sample costs** (220 MHz). The measured handler body is 1.77 µs; the interval includes one timer
read of the measurement itself (~0.82 µs), so the body is ~1 µs. With a register-only workload a sample costs 12.9–16.3 µs:
that is the interrupt and VTimer dispatch path of the firmware. With the mixed workload it costs 20–44 µs, more at
low rates: the rest is the workload refilling its cache after each interrupt. [M] At 1 kHz the sampler takes
1.4% (register-only) to 3.3% (mixed) of the CPU at 220 MHz; at 333 MHz b1 measured 2.2% mixed.

**C5 part 2: wait markers find the running thread.** Samples vs truth: worker 42.48% vs 43.74%; main 30.19% vs
32.27%; "no registered thread" 27.33% vs idle 23.99% (it also holds unregistered system threads); main in its wait
69.81% vs 68.59%. 0 tracking errors; the top of the right thread's own shadow stack was the right function in
1813 of 1819 and 2558 of 2560 samples.

**C7 run clocks are exact enough**: main 31.89% (truth ~32.27%), worker 43.94% (43.74%) over 6 s, 2635 thread
switches. `threadPreemptCount` of main stayed 0 although the worker preempted it hundreds of times, so that field
does not count what its name says [M]. Cost per call at 220 MHz: `sceKernelReferThreadRunStatus` 3.26 µs,
`sceKernelReferSystemStatus` 1.99 µs: one call per registered thread per frame is affordable.

**C9 memory**: the wrap counted 1000 / 1000 / 2,042,908 bytes exactly; a leak of 37 blocks showed as +37 live
and +37,296 B in `mallinfo().uordblks`. Cost at 220 MHz: the wrap 245 ns per malloc+free pair; `mallinfo`
5.75 µs; `sceKernelMaxFreeMemSize` 1.71 µs; `sceKernelTotalFreeMemSize` 1.66 µs. Per frame: fine; per
allocation: only the counters.

**C10 Memory Stick I/O**: counters exact (11 opens, 10 closes, 102 reads, 402,860 bytes). Opening the same file
again cost 11.2 ms (p50, max 11.4) at 220 MHz; MSBENCH measured 15–18 ms at 333 for opens of different files.
4 KB reads: 8.7 MiB/s. The wrap adds 4.6 µs per call (two timer reads and the 64-bit return), negligible next
to a read.

**C11 failed as a detector.** With a busy higher-priority thread (spin ~3 ms, sleep 2 ms at 220 MHz) the probe
read 73.9 / 74.0 / 73.9 MHz, a third of the clock, with a spread of 0.09%: the 1% spread rule cannot catch a
steady disturbance. b3 adds a windowed probe (the minimum of 40 short windows, each about 1 ms) and flags a run
when the long probe and the windowed one disagree by more than 2%.

## 11c. PROFCAL build 3 on hardware (PSP-3008, 330.3 MHz, 2026-12-09)

ARK's game clock was set to 333; the PSP booted at 330.3 MHz, getters 333/166. Log: PSPBench
`results/profcal/profcal_log_psp3008_b3.txt`, 12 screenshots. [M] All of build 3's new checks worked.

- **Clock check**: the 222 request returned 0 and changed nothing (330.3 MHz), the log said `CLOCK NOT APPLIED`,
  and C1 at 222 was skipped as a duplicate. With ARK's clock fixed, user-mode clock changes are no-ops in both
  directions; a profiler can only report the clock, never set it.
- **C11, the windowed probe**: alone 331.3 MHz, with the busy thread 331.3 MHz in all three runs. The long probe
  read 329.2–331.2 alone and 148–157 with the busy thread. The new rule (long vs windowed differ by more than 2%)
  flagged the busy case and passed the quiet one. **v2's environment block uses the windowed probe.**
- **C1 and C2 reproduce build 1** to the nanosecond at p50: `GetSystemTimeLow` 564 ns (186 cycles), a zone
  1166 ns, a cold zone 2000 ns, sprof's `Scope` 1580 / 1690 ns.
- **C3 compensation at 333** (c_zone 1.300 µs, c_inner 0.603 µs): root +0.4%, L100 +0.1%, L10 +0.3%, L1 −7.3%,
  M with 50 empty children −3.4% (0.03 µs; at 220 MHz it was +71%, 0.82 µs, so the parent-with-many-children error
  is the spread of c_zone, not a bias). A/B overhead 85.25 µs against 84.50 predicted (−0.9%).
  The rule stands: show a compensated time only for zones longer than ~5 × c_zone; give parents an uncertainty
  of n_desc × the spread of c_zone.
- **C4**: per-thread shadow stacks 98 cycles a pair with the current-thread check (b2: 105). The single stack
  stays at 49. [I] The difference is mostly the two extra loads and the range check on both enter and exit; a v2
  that knows its thread from the tracker could store the shadow pointer once per thread switch instead.
- **C5 accuracy**, worst share error in points, fixed vs jittered: 1999 µs 0.47 / 2.21; 997 µs 1.26 / 1.17;
  499 µs 0.68 / 0.33; 251 µs 0.82 / 0.94.
  - The fixed period aliased at 220 MHz (4.13 at 997 µs), not at 330 MHz: aliasing depends on the ratio of the
    workload's period to the sampling period, which a port cannot control. Jitter stays.
  - The 2.21 of jitter at 1999 µs is sampling noise: 1258 samples, fB at 29% has a standard error of 1.28 points,
    so 2.2 points is 1.7σ.
  - Every jittered period stayed within 2.3 points.
- **C5 cost per sample at 330 MHz**: 26.8 µs at 2 ms (1.34% CPU) down to 14.1 µs at 251 µs (5.63%) with the
  mixed workload; 9.4–11.0 µs register-only (the firmware's interrupt and VTimer path); handler body ~1.2 µs
  (1.98 µs including one timer read). Same picture as at 220 MHz: most of the cost is the workload refilling its
  cache. **v2 default: 1 kHz jittered, ~2.5% CPU, reported in the capture.**
- **C5 part 2** (two threads, wait markers): worker 32.60% vs truth 33.94%, main 25.05% vs 27.66%, "no registered
  thread" 42.36% vs idle 38.40%, main in its wait 50.31% vs 46.95%; 0 tracking errors. Across b2 and b3 the
  registered threads read 1.3–2.6 points low and "none" 3.3–4.0 points high; the wait flag reads 1.2–3.4 points
  high. [I] Candidates: the moments between a thread's wake-up and its `wait_end` (it runs but is not yet
  current), and unregistered system threads, which "none" includes but idle does not. Open, small, stable.
- **C7**: run clocks main 27.49% (truth 27.66%), worker 34.11% (33.94%). `threadPreemptCount` stayed 0 again and
  `intrPreemptCount` was 428 at 330 MHz (0 at 220 MHz in b2); neither is a reliable preemption count. Cost per
  call at 330 MHz: `sceKernelReferThreadRunStatus` 2.54 µs, `sceKernelReferSystemStatus` 1.29 µs.
- **C9** at 330 MHz: wrap 163 ns per malloc+free pair; `mallinfo` 3.84 µs; `sceKernelMaxFreeMemSize` 1.14 µs,
  `…TotalFreeMemSize` 1.11 µs. Counters exact again.
- **C10** at 330 MHz: reopening the same file 7.61 ms (p50, max 7.72), 4 KB reads 10.1 MiB/s, the wrap 2.2 µs per
  call. Counters exact.

**Validated so far** (PSP-3008): C1, C2, C3, C4, C5, C7, C9, C10, C11. Waiting for the v2 prototype: C6
(sampler against zones in real code), C8 (pacing and the verdict with GE frames), C12 (end-to-end A/B).
The PSP-1000 run of build 3 checks the same on the first model.

## 11d. The v2 prototype (phase 3 started 2026-12-09)

`profiler/sprof2.h` + `sprof2.c` (usage: [profiler_v2.md](profiler_v2.md)) and `tools/sprof2.py` put the
validated pieces together:
- frames with marked waits and a verdict per frame;
- main-thread zones;
- counters;
- registered threads tracked by wait markers, with their run clocks;
- the jittered VTimer sampler over shadow stacks;
- the windowed clock probe;
- calibration of its own costs at init, counted per frame.

PSPBench **PROFV2** (build 1, PPSSPP boot check passed, not yet on hardware) runs it on a synthetic frame
with five scenarios (CPU, GE, PRESENT, PACING, IO) for C8, the sampler against zones for C6, and the same game
code built without the profiler for C12.

## 11e. PSP-1000 (2026-12-09): PROFCAL build 3 and PROFV2 build 1

**PROFCAL b3 on the PSP-1000** (330.3–332.0 MHz; ARK's clock fixed at 333 on that card, so 222 was
`CLOCK NOT APPLIED` as designed). Log: PSPBench `results/profcal/profcal_log_psp1000_b3.txt`. The PSP-3008
figures hold on the first model [M]:
- **C1**: `GetSystemTimeLow` 563 ns / 186 cycles (3008: 564).
- **C2**: zone 1166 ns, cold 1895 ns, sprof `Scope` 1577 / 1689 ns.
- **C4**: shadow pair 49.1 cycles, per-thread 98.1.
- **C9**: identical to the 3008 (wrap 163 ns, `mallinfo` 3.83 µs).
- **C5**: worst share error ≤ 1.4 points at every period; per-sample cost 13.9–27.0 µs; part 2 within 0.3 points
  of the 3008.
- **C7**: run clocks within 0.2 points of the truth. `threadSwitchCount` moved by 3 over 6 s here and by 3496 on the
  3008 in the same test, so it is **not** a usable count.
- **C11**: the windowed probe read 332.0 MHz alone and with the busy thread; the rule caught the disturbance.
- **C3**: root +0.6%, A/B −1.5%. The parent with 50 empty children read +68% (0.53 µs) here and −3.4% (0.03 µs)
  on the 3008 at the same clock. That is calibration spread (1% of c_zone × 50), as the 220 MHz run suggested.
  The host tool's uncertainty for such parents, n_desc × 2% × c_zone = 1.3 µs, covers it.
- **C10**: reopening the same file cost 12.9 ms. That is another Memory Stick, not the console: the 3008 card gave
  7.6 ms.

**PROFV2 b1 on the PSP-1000** (332.0 MHz windowed; results `results/profv2/psp1000_b1/`):

| Scenario | verdict | vblanks | median frame | CPU active | GE wait | vblank wait | profiler |
|---|---|---|---|---|---|---|---|
| CPU | CPU 270/270 | 2 | 33.33 ms | 23.96 | 5.44 | 3.93 | 309 µs |
| GE | **GE 270/270** | 2 | 33.33 | 2.63 | 29.73 | 0.96 | 308 µs |
| PRESENT | present 270/270 | 1 | 16.64 | 2.49 | 2.73 | 11.42 | 182 µs |
| PACING | CPU 270/270 | **2 on every frame** | 33.33 | 22.73 | 2.73 | 16.22 | 308 µs |
| IO | present 261, **IO 9** | 1 (the 9 read frames 2) | 16.64 | 2.49 | 2.73 | 11.42 | 183 µs |

- **C8: four of five pass. The verdict was right in every frame of CPU, GE and PRESENT, and in all 9 IO frames.**
- **PACING failed, by the bench's fault, not the profiler's.** The scenario's loads were cycle counts that
  assumed 11 cycles per spin iteration. The hardware takes about 13 (a taken branch costs more), so "12 + 8 ms"
  ran 14.3 + 9.6 ms, and the "light" PACING frame (6 + 6 ms planned) needed 17 ms with the GE, one vblank too many.
  The profiler reported exactly that: 2 vblanks and verdict CPU on every frame. PROFV2 b2 sizes the loads in
  microseconds, calibrated against the timer at boot (`spin_us`), and PACING becomes 4 + 4 or 14 ms: the odd frame
  needs two vblanks even with no GE time, the even one fits in one with ~5 ms to spare.
- **C6 passes**: the samples put physics at 59.25% ±1.13 and ai at 40.02% ±1.13 of the main thread. The zones
  around the same functions gave 59.7% and 40.0% of the frame's work. 10,031 samples, 28% of them with no
  registered thread running (the frame's waits).
- **C12 passes**: the CPU scenario's work was 23.690 ms without the profiler and 24.003 ms with everything on
  (zones, waits, hooks, sampler at 1 kHz, run clocks): +313 µs. The profiler's own estimate per frame was
  309 µs (−1.3%), 0.94% of the frame.
- The capture summary: calibration timer 563 ns, zone 1450 ns (the full `sprof_zone_begin/end` with its checks),
  hook pair 299 ns, sample 7.8 µs (interrupt path); profiler RAM 1059 KB.

## 11f. PROFV2 build 2 on the PSP-1000 (2026-12-09): C6, C8, C12 pass

Clock 332.0 MHz (windowed). The spin calibrated itself at 13.05 cycles per iteration (build 1 had assumed 11).
Files: PSPBench `results/profv2/psp1000_b2/`. [M]

- **C8 passes in all five scenarios**: CPU 270/270 CPU, GE 270/270 GE (GE wait 29.73 ms), PRESENT 270/270
  present, PACING 270 of 270 frames with the planned vblank count (verdict CPU on the 2-vblank frames, present on the
  others), IO 9 of 9 read frames judged IO.
- **C6 passes**, now in three scenarios (`tools/sprof2.py funcs` with `PROFV2.sym`; truth = the zones around the
  same functions):

  | Scenario | physics sampled | physics zones | ai sampled | ai zones |
  |---|---|---|---|---|
  | CPU (12 + 8 ms) | 59.33% ±1.23 | 59.6% | 40.14% ±1.23 | 40.0% |
  | PACING (4 + 4 or 14 ms) | 30.86% ±1.44 | 30.8% | 68.26% ±1.45 | 69.2% |
  | PRESENT (1 + 1 ms, 646 samples) | 49.38% ±3.86 | ~50% | 46.44% ±3.85 | ~50% |

- **C12 passes, closer to the limit**: the CPU scenario's work was 20.121 ms off and 20.386 ms on, +265 µs. The
  profiler's estimate was 313 µs (+18%; build 1 on the same console: +313 µs actual vs 309 estimated).
  - About 80% of the estimate is the sampler: ~33 samples per frame × 7.8 µs.
  - The 7.8 µs is the interrupt path, calibrated on a register-only spin, which is what this workload is.
  - The calibrated zone cost moved from 1450 ns (build 1) to 1970 ns (build 2), with the same zone code. [I] The
    code and data layout changed with the build, and cache placement moves small costs by tens of percent.
  - The A/B itself compares two separate 9-second runs, so it carries their drift.
- What the prototype needs next [I]:
  - interleaved A/B blocks, to take run drift out of C12;
  - a zone calibration that is a mean over a longer run, not a best-of-5;
  - the sampler's cost reported as a range. The interrupt path is the floor. Real code adds its cache refill,
    which made 14–27 µs per sample in PROFCAL's mixed workload against 9–11 µs register-only.

**PROFV2 build 3** (built 2026-12-09, PPSSPP boot check passed, not yet on hardware) applies the three
improvements:
- **C12 interleaved:** 10 blocks of 30 CPU-scenario frames alternate off and on. The first 5 frames of each block
  are dropped, and the sampler's timer is paused in the off blocks (new `sprof_sampler_pause`).
- **Zone cost:** the median of 10 run means of 400 zones; the best run is kept beside it.
- **Sampler cost as a range:** calibrated on a register-only spin and on a 12 KB read/write working set. A frame
  reports `prof_us` (the floor) and `prof_hi_us`.
- **Pass rule:** C12 passes when the A/B difference lies between 0.8 × the low and 1.2 × the high estimate.

## 11g. PROFV2 builds 2 and 3 on the PSP-3008 (2026-12-09), and what C12 taught

331.3 MHz, spin 13.03 cycles per iteration. Files: PSPBench `results/profv2/psp3008_b2/`, `psp3008_b3/`. [M]

- **C8**: both builds, all five scenarios, every frame as on the PSP-1000. CPU 270/270 CPU, GE 270/270 GE (GE wait
  29.74 ms), PRESENT 270/270 present, PACING 270/270 with the planned vblanks, IO 9 of 9.
- **C6**: build 3, physics 59.25% ±1.23 and ai 40.13% ±1.23 sampled, against 59.6% and 40.0% from the zones.
  - Build 2's samples gave the same split (59.48 / 39.95).
  - They printed under wrong names: the symbol file on disk was build 3's.
  - **Keep each build's `.sym` with its results.** Build 3's is now in its results folder.
- **C12 failed in both builds as they computed it**:
  - build 2 (separate runs): +248 µs against an estimate of 313;
  - build 3 (interleaved): +287 µs against 420..635.
- **The cause is a modelling error, not noise.**
  - A frame of the CPU scenario has ~33 samples, but only ~20 of them interrupt a running registered thread.
  - The other ~13 land while the main thread is blocked in the GE or vblank wait. They cost idle time, not frame
    work.
  - Counting only the on-CPU samples, from the same captures:

  | Run | A/B actual | old estimate | on-CPU estimate (low .. high) | sample calibration |
  |---|---|---|---|---|
  | b3, PSP-3008, interleaved | +287 µs | 420 .. 635 | **275 .. 405** (−4% at the low end) | 11.2 µs register-only, 17.7 memory |
  | b2, PSP-3008 | +248 | 313 | 209 (−16%) | 7.9 µs, frozen handler |
  | b2, PSP-1000 | +265 | 313 | 211 (−20%) | 7.8 µs, frozen handler |
  | b1, PSP-1000 | +313 | 309 | 238 (−24%) | 7.8 µs, frozen handler |

  - Build 3 calibrates a sample with the real handler (it copies the shadow stack), 11.2 µs. Builds 1–2 calibrated
    with the handler frozen, 7.8–7.9 µs: that undercounted each sample and hid the double counting.
  - With both fixes the low end is within −4% and the range contains the A/B.
- **Fixed in `sprof2.c`**:
  - `prof_us` counts only on-CPU samples;
  - `sprof_frame_info.samples_on_cpu` is new;
  - CALB word 9 = estimator version 1.
- **Fixed in `sprof2.py`**: it recomputes the estimate per frame from the samples, so older captures read correctly
  (now 275 / 209 / 238 µs). The device-side fix itself has not run on hardware yet: one more PROFV2 build verifies
  it.

## 11h. PROFV2 build 4 on the PSP-1000 (2026-12-09): the corrected C12 passes

Clock 332.0 MHz. Files: PSPBench `results/profv2/psp1000_b4/`, with the build's `PROFV2_b4.sym`. [M]

- **C12 passes**: interleaved A/B +317 µs. The estimate counts only the ~20 on-CPU samples of the 33 per frame:
  342 µs at the register-only floor .. 429 µs at the memory-workload cost. The A/B is 0.93 × the low end, inside
  [0.8 × low, 1.2 × high]. The profiler costs 1.0% of the CPU scenario's 33 ms frame.
- **C8**: PACING 270 of 270, IO 9 of 9. The other verdicts are as in builds 2–3.
- **C6** (CPU scenario): physics 59.54% ±1.23 sampled against 59.6% from the zones, ai 39.74% against 40.0%.
  PACING: ai 68.62% ±1.44, physics 30.50%, against ~69/31 by construction.
- The sample calibration moved between runs: 14.2 µs here, 11.2 µs in b3 on the PSP-3008, both register-only.
  It is one timed run at init. The next prototype takes the median of three.

## 11i. PROFV2 build 5 (built 2026-12-09, not yet run on hardware)

Build 5 adds what C9, C10 and the thread question need. Checked in PPSSPP for booleans only. [M emulator, booleans]

- **Memory and Memory Stick counters** (`sprof2_wrap.c`, linker `--wrap`): per frame the allocations, frees,
  bytes allocated and live blocks; the heap use and largest free block (`mallinfo`, `sceKernelMaxFreeMemSize`);
  IO calls, bytes and time, with the main thread's IO time apart. An IO call of a registered thread is a
  marked IO wait. The capture header is version 2 (10 more words per frame); `sprof2.py` reads both versions.
  `sceIoLseek32` was added to the wrap list after reading a port that seeks with it.
- **MEMIO scenario**: 20 allocations of 64..672 bytes (7,360 bytes) and 19 frees per frame, and a 128 KB read
  every tenth frame. PPSSPP gives exactly these counts (IO_CALLS 3, IO_BYTES 131072 on the read frames).
- **THREADS scenario**: a registered worker at priority 0x18 spins 3 ms and sleeps 7 ms in a marked wait. It
  gives the two-thread case for the open attribution question: the summary prints samples against run clocks
  per thread, and the near-boundary count of samples that fall within 150 µs of a wait edge.
- **Self-cost estimate**: the sample cost is calibrated as the median of three runs; the estimate counts only
  on-CPU samples (section 11g). C12 is interleaved A/B with a PASS/FAIL line, as in build 4.
- **Thread attribution**: answered by the hardware run, section 11k.

## 11j. PROFGE build 1 (built 2026-12-09, not yet run on hardware)

The pass replay is in `gesamp` (`gesamp_request_pass_replay`, `gesamp_last_pass_replay`,
`gesamp_set_pass_ids`; [gesamp.md, Pass replay](gesamp.md#pass-replay)). PROFGE (PSPBench `profge/`) runs G1–G3
as specified above, with seven frames: the 3-pass frame built fast, CPU-starved, as CALLs plus a non-pass signal, and
over two lists; VB (vertex-bound), J16 (fill-bound) and a frame without markers.

- **Design choice**: the cut is made in place (the marker's SIGNAL word becomes FINISH for one replay), not in a copy
  of the list. libgu lists hold absolute JUMPs over `sceGuGetMemory` data, so a copy would jump back into the original.
- **Vertex side**: a 1×1 scissor (prologue list + every SCISSOR word patched), not a 1×1 viewport: through-mode
  sprites and clears ignore the viewport, and the scissor leaves transform, clipping and culling unchanged.
- **Found in PPSSPP**: the replay walk refused every JUMP inside a CALLed sub-list, so any baked list containing
  `sceGuClear` made the frame unreplayable (the frame replay too). Forward jumps of at most 1 MB are now allowed there.
- **PPSSPP (boolean only)**: the release EBOOT boots and finishes; G1/G2 70 of 70 probes `ok`, G3 1000 of 1000, image
  and context unchanged, every patched word restored. Its GE times are not real.
- **PSP-1000 (2026-12-09): build 1 powered the console off** during the run ("seems to hang, then turns off"). The
  card held only the EBOOT: the log is written once at the end, and the 5 s watchdog left nothing. Cause not known.
  Review found one certain bug (the watchdog's 4 KB stack was too small for the `pspDebugScreenPrintf` it calls on a
  hang, so a real hang would have crashed it) and one latent risk (gesamp's own `.bss` lists written uncached without
  a D-cache writeback-invalidate first; covered in PROFGE by an earlier writeback of the whole cache). No address
  above 32 MB and no VRAM beyond 2 MB is used.
- **Build 2**: a crash-safe trail (`profge_trail.txt`, one open-append-close line before every stage, frame, probe and
  G3 iteration), test groups chosen at start (TRIANGLE G1, CIRCLE G2, CROSS G3; SQUARE = a line before every GE replay
  through `gesamp_set_trace`), G1 without the fill split so the cut and the scissor patch are tested apart, a 16 KB
  watchdog stack plus `sceGeBreak` on a hang, gesamp stopped before `sceKernelExitGame` on HOME. PPSSPP: 140 of 140
  probes ok, G3 1000 of 1000.
- **Build 2 on the PSP-1000** (333/166, on charge, all groups, 52.4 s): no power-off. Pass replay within ±0.8 points of the
  truth in every frame except F3c (CALLed passes + a non-pass SIGNAL right before marker 1): there the cuts at markers 1
  and 2 were ignored (fill 2.450 ms against 1.465, strips and sprites ~0). G3 999 of 1000: probe #93, F3c, ended with
  a patched word not restored and the image changed. The signal method was off by up to ±55 points in F3/F3s/F3c, as
  expected. Log: PSPBench `results/profge/psp1000_b2/`.
- **Build 3**: replays run with every SIGNAL + END turned into NOP NOP (restored and read back afterwards); after every
  replay the GE must be idle, else `sceGeBreak` and status `runaway`. New frames F3k (CALLs only) and F3a (adjacent
  signal only) separate the two suspects; G4 (opt-in) replays them with the signals kept, as in build 2.
- **Build 3 on the PSP-1000** (2026-12-10, two runs, 333/166): no FAIL row. F3c, F3k, F3a pass in G1 and G2; `ge_late` 0,
  runaway 0, image/context/patch 0 everywhere; G3 1000/1000 in both runs (probe 6.43 ms mean, 7.83 max). **G4, signals
  kept as in b2, also passed** (F3c fill 1.4766 vs truth 1.4647): b2's failure did not come back.
- Layout: b2 rebuilt byte for byte (md5 c034c744) puts `frame_list` at 0x088FCFB0 and the pass lists at 0x08890EF0, both
  48 bytes into a 64-byte line; b3 puts `frame_list` on a line boundary. F3c's top-level list is a few dozen words, so its
  markers all sit in its first lines, while F3's are deep in a long list. Hypothesis (not proven): an alignment-dependent
  effect in how the GE fetches, or the firmware reads, the words around a patched SIGNAL.
- **Build 4**: G5 (opt-in) draws F3/F3c/F3k/F3a with the frame list and the CALLed pass lists at offsets 0/16/32/48 in
  a 64-byte line, signals neutralized and kept; the log gives every list buffer's address. Pending: b4 on the PSP-1000
  (G5) and on the PSP-3008. b1's power-off is not explained.
- **Build 4 on the PSP-3008** (2026-12-10, G1+G2+G3+G5): G1, G2, G3 (1000/1000) pass. **G5: with the frame list and the
  CALLed pass lists both on a 64-byte boundary, F3c and F3k replays ran almost nothing** — every prefix, the whole-frame
  replay too, signals neutralized or kept (the probe took ~16 ms in the trail instead of ~34, i.e. the ~18 ms of replays
  are missing), while the frame itself drew normally (2.6 ms). Offsets 16/32/48 fine; F3 and F3a (no CALL) fine at every
  offset. This is a different symptom from b2 on the PSP-1000 (cuts ignored, at offset 48). The method has a real
  layout-dependent failure with CALLed lists; cause unknown.
- **Build 5**: G5 becomes a diagnosis: F3k with frame-list offset × CALL-list offset (4 × 4); per cell the pass probe,
  the same with `GESAMP_PASS_FLUSH` (an untimed CALL/RET list before every replay), gesamp's frame replay and two replays
  by PROFGE without gesamp; after each the time and the GE command shadows (last CALL, JUMP, BASE, VADDR, PRIM). gesamp
  gains `full_raw_us`/`shadow` diagnostics in both result structs.
- **Build 5 on the PSP-3008** (2026-12-10): the **frame-list** offset decides, the CALL-list offset does not. Frame list at
  +0: every pass-probe replay ran nothing (whole-frame replay 23–33 µs raw, every rep; FLUSH did not help); +16/+32: fine;
  +48: whole replay fine but cuts ignored (b2's symptom). In every cell gesamp's frame replay and PROFGE's own replays of
  the same list without gesamp were right (2.44–2.54 ms vs 2.43). In the empty replays the CALL shadow was 0x0A802C08
  (left by the context restore), JUMP/BASE/VADDR/PRIM were the frame's: the GE never ran our list. b5's own `frame_list`
  sat at +0, so G1 failed for F3c/F3k/F3a/VB/J16 (F3, F3s, NOMK passed) and G3 counted 1000 empty replays as ok. Common
  factor of every failure: a replay of a list at the address where its words had just been patched in place for a cut.
  Mechanism not proven at the time; found later (stale D-cache line written back by `sceGeRestoreContext`), see
  [gesamp.md](gesamp.md), "Why an in-place replay can come back empty or without cuts".
- **Build 6**: gesamp replays fresh **copies** of the top-level lists (cut and signal NOPs in the copy, `sceGuGetMemory`
  JUMPs moved, written through the cache and written back; 8 × the lists' size, 64 KB–1 MB, memalign; in place as a
  fallback, reported in `copied`). G3 fails a probe whose whole-frame replay is under 90 % of the frame's truth (over 110 % only counted as "slow"). G5
  compares copies, copies at one fixed address (`GESAMP_PASS_COPY_SAME`, address reuse test) and in place
  (`GESAMP_PASS_IN_PLACE`) for F3k, F3a, VB at frame-list +0/+16/+32/+48.
- **Build 6 on the PSP-3008** (2026-12-10, G1+G2+G3+G5; `frame_list` again at +0): **no FAIL row**, `copied` = 1
  everywhere. G1: pass times within ±0.35 points of the truth in all 9 frames (F3 fill 1.471 vs 1.464 ms, strips 0.678
  vs 0.677, sprites 0.288 vs 0.292); the signal method on the same frames −44…−56 / +46…+56 points. G2: vertex side
  vs the baked 1×1 pass within 0.012 ms; vs GEBENCH A ×1.002–1.018 (strips), ×0.997 (VB), ×1.042 (J16). G3 1000/1000,
  0 empty, 0 slow, probe 6.94 ms mean. G5: copies 12/12, copies at one fixed address 12/12 (address reuse is not the
  trigger), in place 11/12 (F3k@+0 empty): the in-place failure depends on history, the copies do not.
- **Build 6 on the PSP-1000** (2026-12-10, same addresses as the PSP-3008 run): no FAIL row, `copied` = 1 everywhere,
  G3 1000/1000 (0 empty, 0 slow), G5 copies 12/12 and fixed-address copies 12/12; in place failed in exactly the same
  cell (F3k@+0, empty). With identical addresses on both models the in-place failure follows the layout, not the model.
- **Verdict**: the pass replay (copies) is validated on the PSP-3008 and the PSP-1000 at 333/166 for G1–G3. The
  in-place mechanism is found since (gesamp.md; measured on both models); b1's power-off on the PSP-1000 was never reproduced.

## 11k. PROFV2 build 5 on the PSP-1000 (2026-12-09): memory, IO and the two-thread case

Clock 332.0 MHz. Files: PSPBench `results/profv2/psp1000_b5/` with `PROFV2_b5.sym`. [M]

- **C8, C9, C10 pass.** Verdicts are right in all 270 frames of CPU, GE and PRESENT; PACING has the planned
  vblank count in 270 of 270; IO 9 frames. MEMIO is exact in 270 of 270 frames (20 allocs, 19 frees, 7,360
  bytes); the reads are exact in 27 of 27 frames (3 calls, 131,072 bytes), and in 9 of 9 in the IO scenario.
- **C12 passes:** interleaved A/B gives +289 µs against an estimate of 237..432 µs. With the median-of-three
  calibration the sample costs 7.9 µs register-only and 17.7 µs on the memory workload.
- **C6 passes:** physics 59.36% ±1.23 sampled against 59.8% from the zones; ai 39.91% against 40.2%.
- **The first two-thread result looked 2-3× off; that came from the host's denominator.** A frame's run clocks
  are the change since the last reading, and the device read them only at frame end. The first frame of every
  capture carried everything since the previous capture: 13.3 s of idle and 1.9 s of main in THREADS, 24 s of
  idle in GE. The 30 on-blocks of C12 each carried the 1 s off-block before them. Leaving those frames out, the
  single-thread scenarios agree within 0.4 points (CPU: main 61.17% sampled against 61.36% run clocks). The
  device now takes a new baseline when a frame begins more than 2 ms after the last reading, and at
  `sprof_thread_register`. The host leaves out the first frame and any frame after a gap, so older captures read
  right too.
- **THREADS, corrected denominator:** main 41.58% sampled against 41.10% run clocks, worker 28.63% against
  30.35%, nobody 29.79% against 28.55%. The worker is 1.7 points low.
- **Cause: samples are pulled to the worker's wake.** Of 600 wakes from `sceKernelDelayThread`, 243 had a sample
  40-60 µs before the worker's `sprof_wait_end`, where a uniform spread puts ~12. The VTimer and the sleep share
  the system timer, so the sample is taken at the wake instead of on its own schedule. At that moment the worker
  has not run yet, and the sample reads main (133) or nobody (110). Around the main thread's waits (woken by
  vblank and GE interrupts) the nobody samples lie flat from 0 to 400 µs. That is why the old rule, which moved
  samples near any boundary, gave main +2.4 points.
- **New `--reattribute` rule:** a nobody sample within 100 µs before the wake of a registered thread other than
  main goes to that thread. On THREADS it gives main 41.58 / worker 30.44 / nobody 27.98 against 41.10 / 30.35 /
  28.55, all within 0.6 points. It was fitted on this capture; the PSP-3008 run confirmed it (section 11m), and
  it is now the default.
- **Zones under preemption:** in THREADS, main's ai zone reads 7.09 ms self and physics 4.08 ms, for 4 + 4 ms of
  work. The worker at the higher priority runs inside those zones, so zone time includes it. The samples give main's
  own split: ai 49.7%, physics 49.0%. When other registered threads preempt main, read zone times with the run
  clocks. Taking the other threads' running time (known from their wait marks) out of the zones is a later
  feature.

## 11l. PROFK build 1: K1 and K2a (built 2026-12-09, not yet run on hardware)

The owner approved K1 and K2a. They are two EBOOTs, one per step; see PSPBench `profk/README.md` and the status
note in `PROFILER_V2_KERNEL_WRITE_TABLE.md`.
- **PROFK1**: ten workloads, each alone between two snapshots of the 20 counters, 3 times, against an empty
  window. The workloads are L1 loads, cached stores, a DDR pointer chase, uncached loads, uncached stores,
  `add.s`, `vadd.s`, 64 KB of straight code, a dirty-line writeback sweep, and a 200 ms sleep. The kernel reads go
  through `kuKernelCall`; their cost is logged.
- **PROFK2A**: a kernel VTimer handler in `profk2a.prx` records EPC, Status, Cause, CP0 control register 14,
  its `$sp`, and two bounded windows of kernel RAM. It does this while the main thread spins in two loops at known
  addresses, sleeps, or loops on a syscall. The EBOOT reports which window offsets hold the spin range and the
  known `$ra`.
- PPSSPP, booleans only: PROFK1's workloads and log run; PROFK2A's module loads and fills the block. No kernel step
  runs in the emulator.

## 11m. PROFV2 build 5 on the PSP-3008 (2026-12-10): the wake rule holds on a second console

Clock 331.3 MHz. Files: PSPBench `results/profv2/psp3008_b5/`. [M]

- C8, C9 and C10 pass exactly as on the PSP-1000. C12 passes: +286 µs against an estimate of 237..470 µs.
- C6: physics 59.45% ±1.23 sampled against 59.8% from the zones; ai 39.88% against 40.2%.
- Single-thread run-clock check (gap frames left out): CPU 61.12% sampled against 61.35%, PACING 52.93% against
  53.43%.
- **THREADS confirms the wake bias and the rule from section 11k on data the rule was not fitted on.**
  - The cluster sits at the same place: 204 samples 40–60 µs before the worker's 610 wakes (84 read nobody, 120 read
    main). Elsewhere a few per 20 µs bin.
  - Raw: main 41.22 / worker 29.08 / nobody 29.70 against run clocks 40.78 / 30.40 / 28.81. Corrected: main 41.22 /
    worker 30.46 / nobody 28.32, all within 0.5 points.
- `sprof2.py` now applies the rule by default; `--raw` turns it off. Single-thread captures are unchanged by it.

## 11n. PROFK build 1 on the PSP-1000 (2026-12-10): K1 counts right, K2a finds the PC

Clock 332.0 MHz. Files: PSPBench `results/profk/psp1000_b1/`. [M]

**K1, counters.**
- `k1_start` read 0x00000000 from the enable register, then wrote 1. A `k1_read` through `kuKernelCall` takes
  129 µs (median of 21).
- Six workloads finished, 3 runs each, with medians minus the empty window. The pspsdk order holds for every
  counter they exercise:

  | reg | pspsdk name | under |
  |---|---|---|
  | 1, 2 | systemck, cpuck | identical; cycles: chase 19.04 M in 57.31 ms = 332 per µs |
  | 3 | internal | +3.5 M for 2 M cached stores |
  | 4 | memory | +17.4 M in the chase, +9.7 M for uncached loads (stall cycles) |
  | 8 | bus_access | follows reg 4 |
  | 9 | uncached_load | +262,224 for 262,144 |
  | 10 | uncached_store | +262,144 exactly |
  | 11 | cached_load | +2,000,000 exactly |
  | 12 | cached_store | +2,000,000 |
  | 14 | d_miss | +262,442 for 262,144 |
  | 16 | cop0_inst | 1,122 per read pair: the bridge path itself |
  | 17 | fpu_inst | 15 per read pair |

- **The console powered off** at the start of the next workload, `fpu`. Cause, from K2a's dump of the thread
  context (below): the firmware starts every thread with its FPU registers set to the signalling NaN 0x7F800001,
  and FCR31 = 0x00000E00 (traps on invalid, divide-by-zero and overflow). Build 1's `w_fpu` added 0 to
  `$f0..$f7`, which the program had never written (its double maths is soft-float). The first `add.s` raised an
  invalid-operation trap. Nothing ties it to the counters.
- **PROFK1 build 2 ran clean on the PSP-1000** (2026-12-10, 332.0 MHz, no charger). Its kernel
  functions have the same instructions as build 1. Its changes:
  - FCR31 trap enables cleared at start (0x00000E00 → 0x01000000);
  - every FPU and VFPU register written before use;
  - a dry pass of all 11 workloads with the counters off;
  - a log line flushed before every step.
  No power-off, which confirms the FPU-trap explanation.

  Every workload moved its pspsdk-order register by the expected count (median minus empty, against the
  expected):

  | workload | reg | × expected |
  |---|---|---|
  | l1load | 11 | 1.0000 |
  | store | 12 | 1.0002 |
  | chase | 14 | 1.0013 |
  | uncload | 9 | 1.0003 |
  | uncstore | 10 | 1.0000 |
  | fpu | 17 | 1.0000 |
  | vfpu | 18 | 1.0000 |
  | imiss | 13 | 1.0085 |
  | wb | 15 | 1.0022 |

  - Sleep: reg 1 (systemck) keeps counting while reg 2 (cpuck) shows 2.8 per µs: the CPU halts. Reg 7 (sleep)
    +258k.
  - Regs 5 (copz), 6 (vfpu), 16 (cop0_inst) and 19 (local_bus) stayed within 1,000 of empty in every workload.
  - Reg 3 (internal) moves mainly with cached stores (+3.5 M for 2 M; a few thousand elsewhere).
  - Regs 4 (memory) and 8 (bus_access) count stall and bus cycles under DDR, uncached, I-miss and writeback traffic.
  - **The pspsdk order is right for every register tested; PSPTEK's order, shifted by one, is not.**
- **The enable bit is cleared by a power cycle.** b2 started after b1's power-off and a reboot, and its K1-R0 read
  0x00000000. `k1_stop` restored 0, rc 0.

**K2a, the interrupt context.** In all four phases (256 samples):
- CP0 control register 14 points to the interrupted thread's saved context, one area per thread: 0x88097580 for
  the main thread, 0x88049680 for the idle thread.
- The words of that context:

  | word | content |
  |---|---|
  | 10 | FCR31 (0x00000E00) |
  | 13 | Status (user 0x8613, kernel 0x8603) |
  | 14 | EPC |
  | 16 | Cause (bit 31 = branch delay) |
  | 17–47 | GPR r1–r31 (a0 = word 20, gp = word 44, sp = word 45, ra = word 47) |
  | 48–63 | FPU registers |

- `mfc0 $14` in the handler equals word 14 in all 256 samples, so the CPU's EPC can be read directly.
- Spin phases: the EPC lies in the spin loop in 63 of 64 and 64 of 64 samples. The one miss was inside
  `sceKernelGetSystemTimeLow`, which that phase's loop calls. Word 47 holds the spin loop's return address in
  63/64 and 64/64.
- The handler runs on one interrupt stack (`$sp` 0x88028490 every time). The 256 words above it hold neither
  value.
- In the syscall phase the EPC is in kernel text (0x88023ad4, Status 0x8603), and 39 of 64 samples have the
  branch-delay bit set.

## 11o. K3 in sprof2 and PROFV2 build 6 (built 2026-12-10, not yet run on hardware)

The owner approved write-table item K3 after the TPROF b3 bench of a separate kernel-research project passed on both consoles:
- with bits 8–9 of 0xBC000030 set, the counter block reads from user mode at 0x5C400000;
- a 20-word snapshot costs 454 cycles.

The owner's choices:
- suspend/resume uses the strict variant: close before suspend, re-open only if the register reads 0;
- the kernel fallback is off by default;
- per-zone words: cycles, stall, D-miss, I-miss.

- **sprof2_hw.c** (optional module; sprof2.c keeps no kernel dependency and gets null-checked hooks):
  - kernel mode only in `k_open` / `k_close` / `k_reenable` / `k_snap` / `k_clear`, through `kuKernelCall`;
  - user reads of the window are guarded by a read flag, so a close on another thread (HOME, power callback) waits
    for a read in flight;
  - states: window, kernel (opt-in), off, plus a flag for invalid frames;
  - transitions are logged in the capture (HWEV);
  - frame deltas go to HWFR, zone deltas to HWZN; calibration (snapshot, per-zone cost, empty-zone and per-sample
    counter footprints) goes to HWCF.
- **tools/hwcheck.py** checks a linked ELF against K3 with a may-dataflow over each function's control-flow graph
  (delay slots, branch-likely, calls).
  - On sprof2_hw it passes.
  - Five injected violations were all caught: a store to 0xBC000034, a store to counter word 1, a window load at
    +0x50, a store through the window, a store at 0xBC400050.
  - PROFV2's build stops on a violation.
- **PROFV2 b6:**
  - the build 5 scenarios run with the counters attached, so C12's A/B now includes their cost in the estimate;
  - then H1–H4 and H7 (README);
  - H5 is the close on X and on HOME;
  - H6 (L held) uses kernel snapshots only.
- PPSSPP, booleans only: the state is off (emulator) and the capture says so; every build 5 scenario and C12 pass;
  sprof2.py reads the new chunks.

## 11p. PROFV2 build 6 on the PSP-1000 (2026-12-10): the window passes; the fallback is removed (build 7)

Clock 332 MHz. Files: PSPBench `results/profv2/psp1000_b6/` (log, prof000–037, PROFV2_b6.sym). [M]

**Runs A (exit by X) and B (exit by HOME), the window path: everything passes.**

| test | result |
|---|---|
| H1, frame deltas minus an empty frame | l1load ×1.0004, chase ×1.0014, uncload ×1.0003, imiss ×1.0085, wb ×1.0023 |
| H1, zone deltas | chase ×1.0012, imiss ×1.0072 |
| H2, stall share | ALU 0.94% and 1.02%, chase 91.36% |
| H3, per-zone cost | +555 and +554 µs measured, 570 µs estimated |
| H4, health check | 1 re-enable, 1 invalid frame |
| H5, close | bus register read back 0 after X and after HOME |
| H7, main ALU zone with a memory-bound worker | 32.05% and 31.46% stall; 1.1% without |
| C8, C9, C10 | exact |
| C12, with the counters on | +351 µs (estimate 324–434) and +355 µs (316–430): pass |

- Frame snapshot 600 ns; per-zone counters +1,425 ns per zone. On hardware the per-zone reads cost more than
  planned, but they are counted in the estimate.
- The PC report on these captures:
  - H2: ALU 0.9% stall, chase 91.4% stall, 13.7 D-misses per 1,000 cycles;
  - H7: 124 calls of the main zone, exactly 50% flagged "mixed" (the 62 frames with the worker).

**Run C (H6, kernel-snapshot fallback) was broken, and the fallback is removed in build 7.**
- **It read nothing.** The bench attached the fallback with the default configuration, whose `kernel_fallback` is
  0. So `k_open` was called with "do not open the window" but without "start the counters". The enable was never
  set, and every `k_snap` returned −2 before touching the hardware. That gives 2,352 "kernel errors" (one per
  frame) and 0 H1 frames.
- **0x7FFFFFFF** is the sentinel `k_close` returns when the window was not open. In that state `k_close` writes
  nothing: neither K3-W2 nor K1-W2 ran.
- **So run C's only kernel-side activity** was one read of 0xBC000030 (K3-R0) and ~2,360 `kuKernelCall` round trips
  to functions that returned at once. No hardware write at all.
- **The power-off** of the first run-C attempt happened during that. Its cause is not known.
  - The only kernel-side difference from runs A/B is the per-frame `kuKernelCall`, which the window path does
    only at attach, close and re-enable.
  - **Build 7** removes the fallback: no `k_snap`, no K1-R1, no `kernel_fallback`, no H6. No path now calls the
    kernel once per frame.
  - The disassembly of build 7 shows `kuKernelCall` only in open_window, close_all, `hw_frame_begin` (the
    health-check re-enable, after a failed check only) and the H4 bench call.

**Build 7 on the PSP-1000 (run A, exit by X): everything passes again.** Files: PSPBench
`results/profv2/psp1000_b7/`. [M]
- H1: l1load ×1.0004, chase ×1.0016 (zone ×1.0013), uncload ×1.0003, imiss ×1.0086 (zone ×1.0072), wb ×1.0024.
- H2: 1.04% / 91.36%. H3: +550 µs against 568 estimated. H4: 1 re-enable, 1 invalid frame.
- H5: read-back 0. H7: 32.04% / 1.14%.
- No kernel errors; C12 passes.

**Build 7 on the PSP-3008 (runs A and B, 331.3 MHz): everything passes; K3 is validated on both consoles.** Files:
PSPBench `results/profv2/psp3008_b7/`. [M]
- Frame snapshot 600 ns; per-zone counters +1,420–1,430 ns per zone.
- H1: l1load ×1.0004, chase ×1.0016 (zone ×1.0013), uncload ×1.0003, imiss ×1.0087 (zone ×1.0073), wb ×1.0024.
- H2: 1.00% / 91.37%. H3: +551 µs against 568–572 estimated. H4 passes. H5: read-back 0 after X; run B ends by HOME.
- H7: 32.1% / 1.2%.
- C12: +359 and +353 µs against 316–483 estimated.

## 11q. What a large port needed (2026-12-15): capture version 3

A large port (private) ran sprof v1 + gesamp on a PSP-3008 at 333 MHz (its reports of 2026-12-08, -11 and -15). Six
gaps, with what sprof2 now does:

| # | gap | sprof2 / sprof2.py |
|---|---|---|
| 1 | With the CPU/GE pipeline (C1), "GE wait = frame − CPU − present" went negative, as unsigned ~4.29e9, and "CPU" absorbed the overlap | `sprof_ge_time`; the overlap formula (signed, clamped, invalid frames counted, formula named); a pipelined-frame flag; `ge_tail` can no longer underflow |
| 2 | `ge_build` ~28 µs per draw, `direct` ~110 ms: compute or memory? | K3 per-zone counters (stall %, misses) plus `summary --per draws`; needs a port run with sprof2_hw |
| 3 | GEDIAG with a restart per toggle | `sprof_gediag_start`: toggles in one run, tagged steps, a per-toggle GE delta, the scissor-1px fill share |
| 4 | A level that ended at ~340 frames left no profile: capture only after 480 frames or on a spike | `sprof_scene`, the save at shutdown, short scenes dropped instead of mislabelled |
| 5 | The session log lost its tail on a hang (the FAT size is updated on close) | `sprof2_log.c`: close and reopen every 2 s between frames, a WATCH file, nothing during USB |
| 6 | Battery and clocks added to the port's header by hand; no heap minimum | `RUNH`: lowest free heap and largest block; battery opt-in; `sprof_note` for ARK settings |

- **Checked in PPSSPP**, booleans only, with a scratch program:
  - scene A saved, short scene B dropped, scene C saved at shutdown;
  - notes in the header;
  - pipelined frames flagged;
  - two GEDIAG toggles over 80 frames, then the normal rendering restored. The summary gives exactly the
    planned deltas (50% and 37.5%) and the fill share.
  - The log has 5 writes and the watchdog file is current.
- Older captures (v1/v2) still read. Capture version 3 adds 5 words per frame and the chunks RUNH / SCEN / NOTE /
  GDIA.
- **Needs hardware:**
  - items 1–3 through a port that calls `sprof_ge_time` from gesamp and wires its GEDIAG toggles;
  - item 5's hang behaviour (pull the battery mid-run, then read the log tail);
  - a PROFV2 build with a real GEDIAG scenario (sprite count and a 1-pixel scissor) once the PSP-3008 has run b7.
- **PROFV2 b8** (built 2026-12-15, not yet run on hardware) holds those known-answer tests (`pipetests.c`):
  - G1: GEDIAG with half the sprites (−50% ±5) and a 1-pixel scissor (fill share ≥ 85%);
  - P1 / P2: a real CPU/GE pipeline, GE-bound and CPU-bound (frame = the longer, overlap = the shorter);
  - each test is a scene; run-header notes; session.txt and WATCH.TXT.
- **What PPSSPP showed:**
  - the flow completes, frames are flagged pipelined (125 of 125), and the reports read right. The GE times
    there are meaningless (the emulator's GE is nearly free), so G1 fails there by design.
  - The first PPSSPP run hung: the pipeline test sized its list from the measured GE time per sprite, ~1 µs in
    the emulator, and asked for 10,000 sprites, overflowing the 256 KB list. It is capped at 200 now.
  - The new watchdog file showed where the program stopped (the last phase before the hang) without a debugger.

**PROFV2 b8 on the PSP-3008 (2026-12-15): everything passes.** Files: PSPBench `results/profv2/psp3008_b8/`. [M]
- The GE costs 272 µs per full-screen sprite, so P1 used 73 sprites and P2 51.
- **G1 (GEDIAG):** baseline 21.77 ms of GE. Half the sprites: 10.92 ms (49.8% saved, against 50 planned). 1-pixel
  scissor: 0.25 ms, a fill share of 98.8%. Full-screen flat sprites are nearly all pixel work, as expected.
- **P1 (GE-bound pipeline):** CPU 14.00 ms, GE 19.87 ms. Frame 19.80 ms, overlap 14.46 ms; 120 of 120 frames
  flagged pipelined.
- **P2 (CPU-bound):** CPU 20.00 ms, GE 13.89 ms. Frame 20.42 ms, overlap 13.87 ms; 120 of 120 pipelined.
- **sprof2.py on the scenes agrees:** P1 limited by GE (122 frames), P2 by CPU (125 frames), overlap = the shorter
  side.
  - **A fix it needed:** in P1 the serially calibrated GE time is 0.4% longer than the frame. The first tool
    version dropped those frames as "GE busy > frame". A GE busy within 5% of the frame now counts as the whole
    frame.
- **The log:** session.txt has 14 lines ending "tests done"; WATCH.TXT shows the last phase (P2), 4 writes,
  0 failures.
- H1–H5 and C12 pass as in build 7 (C12: +307 µs against 261–479).
- **Still open:** the power-pull test of the log (run D).

## 12. Open questions and risks

- **Timer cost.** Measured: 564 ns per `sceKernelGetSystemTimeLow`, so a zone costs ~1.2 µs (section 11a). A
  cheaper time source exists without a kernel export: `syscall 0x10` returns CP0 Count in 94 cycles (282 ns at
  333 MHz) [M] SCCOUNT, PSP-1000 and PSP-3008. It counts CPU-busy cycles only (it nearly stops while the CPU
  sleeps), so it suits compute zones; zones that wait keep the system timer (section 6).
- **Sampler cost.** 12.7–25 µs per sample is close to a thread switch. Why it falls with the rate is open (b2).
- **Interrupt context.** `sceKernelGetThreadId` fails in a VTimer handler, `sceKernelGetSystemTimeLow` works
  [M]. Thread identity comes from wait markers (section 7); threads that block outside marked waits break it.
- **Hook overhead in real code.** 49 cycles per call pair [M]. A port that makes 100,000 instrumented calls per
  frame pays ~15 ms, so the opt-in-per-file rule and the exclusion of tiny functions are mandatory. The profiler
  counts hook calls per frame and reports their cost.
- **Counter labels.** Until K1, no counter value is labelled in any report.
- **Prefix replay.** Turning the end of a pass into FINISH in a copied list must not change the GE state the next
  pass depends on; G1 and G3 check images and context.
- **Bus probe.** One probe per frame samples one moment. It shows pressure, not attribution to a zone. Per-zone
  attribution needs the memory-stall counter (K1).
- **Two consoles only.** Results come from one PSP-3008 and one PSP-1000.

## 13. Sources

Unity (fetched 2026-12-08):
- CPU Usage module: https://docs.unity.com/en-us/engine/6000.0/manual/analysis/profiler/visualizing-data/cpu/cpu
- Profiler markers and overhead markers: https://docs.unity.com/en-us/engine/6000.0/manual/analysis/profiler/markers
- `ProfilerMarker`: https://docs.unity.com/en-us/engine/6000.0/script-reference/unity/profiling/profilermarker
- `ProfilerRecorder`: https://docs.unity.com/en-us/engine/6000.0/script-reference/unity/profiling/profilerrecorder
- Counters reference: https://docs.unity.com/en-us/engine/6000.0/manual/analysis/profiler/counters-reference
- Deep Profiling: https://docs.unity.com/en-us/engine/6000.0/manual/analysis/profiler/deep-profiling
- Memory module: https://docs.unity.com/en-us/engine/6000.0/manual/analysis/profiler/visualizing-data/memory/memory
- Memory Profiler: https://docs.unity3d.com/Packages/com.unity.memoryprofiler@1.1/manual/snapshots-comparison.html
- Profile Analyzer: https://docs.unity3d.com/Packages/com.unity.performance.profile-analyzer@1.2/manual/compare-view.html
- Frame Debugger: https://docs.unity.com/en-us/engine/6000.0/manual/analysis/graphics-performance-profiling/profile-rendering/frame-debugger/frame-debugger
- GPU Usage: https://docs.unity.com/en-us/engine/6000.0/manual/analysis/graphics-performance-profiling/profile-rendering/profiler-gpu
- FrameTiming bottleneck example: https://docs.unity.com/en-us/engine/current/script-reference/unityengine/frametiming
- Highlights: https://docs.unity.com/en-us/engine/6000.0/manual/analysis/profiler/visualizing-data/highlights

Other profilers:
- Tracy: https://github.com/wolfpld/tracy (manual `manual/tracy.tex`; `public/common/TracyQueue.hpp`; v0.9 `TracyProfiler.cpp` for the delay calibration)
- Superluminal: https://superluminal.eu/docs/documentation.html
- Optick: https://github.com/bombomby/optick
- Remotery: https://github.com/Celtoys/Remotery
- easy_profiler: https://github.com/yse/easy_profiler
- microprofile: https://github.com/jonasmr/microprofile
- Trace Event Format: https://docs.google.com/document/d/1CvAClvFfyA5R-PhYUmn5OOQtYMH4h6I0nSsKchNAySU
- Perfetto TrackEvent: https://perfetto.dev/docs/reference/synthetic-track-event
- gprof: https://sourceware.org/binutils/docs/gprof/Implementation.html and https://sourceware.org/binutils/docs/gprof/Sampling-Error.html
- GCC instrumentation options: https://gcc.gnu.org/onlinedocs/gcc/Instrumentation-Options.html
- perf: https://www.brendangregg.com/perf.html; https://man7.org/linux/man-pages/man2/perf_event_open.2.html
- Valgrind: https://valgrind.org/docs/manual/cg-manual.html
- PIX: https://devblogs.microsoft.com/pix/gpu-captures/; RenderDoc: https://renderdoc.org/docs/window/performance_counter_viewer.html
- Razor (public article): https://gamingbolt.com/how-sony-are-pushing-for-60fps-on-ps4-razor-gpucpu-profiler-and-linker-optimizations-detailed
- Profiler disagreement: Mytkowicz et al., PLDI 2010, https://plv.colorado.edu/papers/profilers-pldi10.html
- TAU overhead compensation: Malony & Shende, Euro-Par 2004, https://link.springer.com/chapter/10.1007/978-3-540-27866-5_16
- Score-P filtering: https://www.vi-hps.org/cms/upload/material/tw42/Score-P_filtering.pdf

PSP:
- pspsdk: `src/debug/profiler.c` (counter block, 21 registers), `src/prof/prof.c` + `mcount.s` (gprof),
  `src/user/pspthreadman.h` (run status, system status), https://github.com/pspdev/pspsdk
- uOFW: `src/kd/interruptman/start.S` (interrupt context), `src/kd/ge/ge.c` (stall address), https://github.com/uofw/uofw;
  PSPTEK hardware notes, https://uofw.github.io/upspd/docs/hardware/PSPTEK.htm
- PSPBench report (GEBENCH, GESAMPV, MSBENCH, MEMBENCH, MEBENCH, MEMMAP, PSP-1000 vs PSP-3008):
  https://github.com/SandstoneDev/PSPBench/blob/main/docs/REPORT.md
- This repository: `docs/gesamp.md`, `docs/profiler.md`, `docs/pspmem.md`, `prx/sdbg_prx.c`.
