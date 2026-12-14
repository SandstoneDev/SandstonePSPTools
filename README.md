# SandstonePSPTools

SandstoneDebug is a diagnostics library for PSP homebrew. It installs a crash handler from a companion kernel PRX, records stack and thread status, keeps a tail of application log lines, and shows on-screen markers. The Python symbolizer maps application addresses in crash reports to functions in a GNU linker map.

SandstoneProfiler adds main-thread CPU zones, Graphics Engine markers, frame timings and captures for Perfetto. It has its own library and demo. See the [profiler integration guide](docs/profiler.md).

pspmem hands out the memory a user-mode program can get beyond the newlib heap: the 4 MB volatile block, the VRAM above the frame buffers and the 16 KB scratchpad. It gives the volatile block back to the system for sleep and system dialogs. See [Extra memory](#extra-memory-pspmem) below.

**New in 0.4: hardware counters per zone, capture version 3.**
- `profiler/sprof2_hw.c` (optional, needs ARK) gives the CPU's hardware counters per frame and per zone: cycles,
  memory stall, cache misses. They are read in user mode through a window that a small kernel call opens once and
  closes at exit. This tells a compute-bound zone (about 1% stall) from a memory-bound one (about 91%).
  - `tools/hwcheck.py` checks a linked program's machine code for exactly those kernel accesses.
  - Checked on a PSP-1000 and a PSP-3008 by PSPBench PROFV2 builds 6–8.
- Capture version 3:
  - CPU/GE accounting that stays right with a CPU/GE pipeline (`sprof_ge_time`);
  - a GE cause breakdown in one run (`sprof_gediag_start`; a 1-pixel scissor gives the fill share);
  - a capture per scene (`sprof_scene`);
  - run-header notes and the heap minimum.
- `profiler/sprof2_log.c`: a session log that survives a hang, plus a watchdog file. See
  [docs/profiler_v2.md](docs/profiler_v2.md).

**New in 0.3: SandstoneProfiler v2 (sprof2), per-pass GE time, CPU performance counters.**
- `profiler/sprof2.h` + `sprof2.c`: one header and one C file. A verdict per frame (CPU, GE, present, IO), waits by kind, a 1 kHz sampler with thread attribution, counters, memory and Memory Stick counters, spike capture, and an estimate of its own cost. `tools/sprof2.py` reads the captures and exports Perfetto traces. Validated on a PSP-1000 and a PSP-3008 by [PSPBench](https://github.com/SandstoneDev/PSPBench) PROFV2. See [docs/profiler_v2.md](docs/profiler_v2.md).
- `gesamp` times each GE pass by replaying a **copy** of the frame's display list up to that pass: within about 1 point of the frame time on both consoles (PSPBench PROFGE). Replaying a list patched in place can run empty or ignore the cut, depending on where the list sits in memory. See [docs/gesamp.md](docs/gesamp.md#pass-replay).
- Kernel-mode research, documented only: the CPU performance counters at 0xBC400000, mapped and verified on both consoles, and the layout of an interrupted thread's saved context. Every register access is listed in [the write table](docs/PROFILER_V2_KERNEL_WRITE_TABLE.md); the details are in [docs/PROFILER_V2_RESEARCH.md](docs/PROFILER_V2_RESEARCH.md).

**New in 0.2: the profiler measures Graphics Engine load.** The PSP has no hardware counter for it, so the optional `gesamp` module works it out in user mode and reports how busy the GE was. Each number comes with its measured accuracy on a PSP-3008. See [GE load](#ge-load-how-busy-is-the-graphics-engine) below.

## Build

Install [PSPDEV v20261101](https://github.com/pspdev/pspdev/releases/tag/v20261101) or a compatible release and make sure its `bin` directory is on `PATH`. Run GNU Make from this directory on Linux or WSL. Python 3 is used for symbolization.

```sh
make
```

The build writes `lib/libsdbg.a`, `prx/sdbg.prx` and a ready-to-copy `dist/SANDSTONEDEBUG` folder. It also produces `examples/debug-demo/debug-demo.map`. Use `make debug` to build just the debugger library and PRX. The default build also produces `profiler/libsprof.a`, `dist/SANDSTONEPROFILER` and the GE-load validator `dist/GESAMPV`. `make profiler-demo gesamp-validate` builds only the profiler side. `make memory` builds `memory/libpspmem.a`, and `make memory-demo` also builds `dist/PSPMEMDEMO`.

## Run the standalone example

The PSP needs a homebrew environment that allows the application to load a kernel PRX. Copy `dist/SANDSTONEDEBUG` to `PSP/GAME/` on the Memory Stick. Start **SandstoneDebug Exit Check** from the XMB.

1. Check that the screen says **Catcher armed**. Press **Triangle** for a stack status line in `DEMO.LOG`, then **Square** for on-screen markers.
2. Press **Start** for the release count and exit to the XMB. Check that `EXIT.TXT` records the same positive counts for `handlers_armed` and `handlers_released`. Launch the demo again.
3. Hold **L + R** and press **Cross** to deliberately fault the demo. Wait for the report screen and for the Memory Stick write to finish. After leaving the demo, check `CRASH.TXT` for the build number, stack entries and the `demo_fault_requested` log marker.
4. Resolve the report against the map from the same build.

```sh
python3 tools/symbolicate.py CRASH.TXT examples/debug-demo/debug-demo.map
```

If the screen says **Catcher unavailable**, check the sibling `sdbg.prx` and `DEMO.LOG`. The fault shortcut is available only after this launch records successful handler registration and watcher startup.

## Run the profiler example

Copy `dist/SANDSTONEPROFILER` to `PSP/GAME/` and launch **SandstoneProfiler Demo**. Press **Square** to change the CPU workload and **Cross** to record 120 frames. Once it says **Saved capture**, exit with **Start**. Use `python3 tools/prof2chrome.py prof000.bin` on the file from `profiles/` to inspect the timing trace on the PC.

## GE load: how busy is the Graphics Engine?

The PSP has no hardware GE-utilization counter, and uOFW documents none. `gesamp` (`profiler/gesamp.h`) offers two measurements. Both were checked against known answers on a real PSP.

| Measurement | What it tells you | Accuracy on a PSP-3008 (333/166) |
|---|---|---|
| **Polling** (`busy_pct`): a thread asks the GE driver for its state (`sceGeDrawSync(1)`) about 1000 times a second | How busy the GE's command reader is | Exact when the GE is the bottleneck: idle 0.00%, fully busy 99.92%, a 50/50 duty 48.9% vs 50.9% |
| **Frame replay** (`gesamp_request_replay`, or `replay_every`): the frame's own display lists are drawn once more with no CPU in between, and timed | The GE time of that frame, whatever the CPU did | +0.15 to +0.91 points from the true value in all 9 test frames (50 of 50 replays) |

What polling cannot do: when the CPU sends draws one at a time, the GE's command reader waits at the end of the list while the GE is still drawing. Polling then reads about 0% for a GE that is 15–73% busy. Use frame replay for such frames.

| Test frame (truth = the same draws timed as one pre-built list) | truth | polling | frame replay |
|---|---|---|---|
| idle / fully busy / 4 ms GE + 4 ms CPU | 0 / 100 / 50.9 | 0.0 / 99.9 / 48.9 | – |
| CPU-starved: 120 small strips, 60 µs of CPU work after each | 15.4 | 0.0 | **15.5** |
| CPU-starved, pixel-fill bound: 40 quads of 240×136 px | 46.4 | 0.0 | **47.1** |
| mixed: 8 big quads + 80 strips | 35.5 | 5.5 | **36.0** |
| strips and quads alternating | 73.3 | 0.0 | **73.6** |

Four more facts the same runs established:
- **A GE SIGNAL interrupt fires when the GE reads the command, not when the drawing before it is done.**
  - With 1.8 ms of drawing ahead of a SIGNAL, the interrupt came at 0.54 ms. FINISH fires at completion.
  - So per-pass GE times from `sceGuSignal` markers can move up to ~1.3 ms of fill work into the next pass. Only the time from the first marker to FINISH is exact.
- **The GE reads commands about 1.35 ms ahead of what it draws.**
  - Per-mesh attribution by vertex address (`gesamp_add_range`, `gesamp_top`) is therefore right only for meshes limited by vertex work. It is off by default.
- **Polling costs about 23 µs of CPU per sample**, mostly two thread switches. That is 2.2% at the default 1 kHz, and 10.7% at the maximum rate of ~4.6 kHz. GE speed does not change.
- **Without the stall-address fix the driver never reports "waiting"**, because pspsdk's libgu passes uncached list pointers. `gesamp.mk` adds three linker wraps that fix it.

Enable it next to the profiler, at polling level and 1 kHz:

```make
include $(SANDSTONE_TOOLS)/profiler/gesamp.mk   # -lsprof + the three --wrap options
```

```cpp
#include "gesamp.h"

gesamp_config cfg;
gesamp_default_config(&cfg);   // priority 0x11, 1000 us, polling only
cfg.replay_every = 60;         // optional: exact GE time of one frame per second
gesamp_start(&cfg);            // after sceGuInit; sprof then drives the frame hooks itself

const gesamp_stats *w = gesamp_window_stats();   // last 60 frames: w->busy_pct, w->ub_pct
const gesamp_replay *r = gesamp_last_replay();   // r->replay_ms, r->pct when r->status == GESAMP_REPLAY_OK
```

The replay has rules: lists end with `sceGuFinish`, signals use `GU_BEHAVIOR_CONTINUE`, and the frame clears before it draws. The full method, API, rules and both hardware runs are in [docs/gesamp.md](docs/gesamp.md).

The validator is [examples/gesamp-validate](examples/gesamp-validate) (GESAMPV). Its logs and PSP screenshots are in `results/`. [PSPBench](https://github.com/SandstoneDev/PSPBench) ships the same validator as `gesampv/`, with tables in English and Russian.

## Extra memory: pspmem

`pspmem` (`memory/pspmem.h`) is one allocator for four kinds of memory. Without any kernel code they add about +5.2 MB to the heap:

| Kind | Size | Survives sleep and system dialogs |
|---|---|---|
| `PSPMEM_HEAP` | newlib `memalign` / `free` | yes |
| `PSPMEM_VOLATILE` | 4 MB at 0x08400000 (`sceKernelVolatileMemTryLock`) | **no: the contents are lost every time** |
| `PSPMEM_SCRATCH` | 16 KB at 0x00010000, opt-in | survives sleep |
| `PSPMEM_VRAM` | above your frame buffers: 1.2 MB after a 16-bit double buffer + depth | yes |

The rules:
- The volatile block is a cache and never the only copy of anything.
- Call `pspmem_poll()` every frame.
- Wrap every sceUtility dialog in `pspmem_dialog_begin()` / `pspmem_dialog_end()`.
- Never allocate in partition 5 yourself.

```c
#include "pspmem.h"

pspmem_config cfg = {0};
cfg.flags = PSPMEM_USE_SCRATCH;
cfg.vram_reserved = 0xCC000;                 /* your frame and depth buffers */
pspmem_init(&cfg);
void *cache = pspmem_alloc(PSPMEM_VOLATILE, 3 << 20, 64);

for (;;) {
	if (pspmem_poll() & PSPMEM_EV_REGAINED) { /* the block is back, empty: rebuild the cache */ }
	if (pspmem_volatile_enter() == 0) { /* use cache */ pspmem_volatile_leave(); }
}

pspmem_dialog_begin();                       /* before sceUtility*InitStart */
/* ... run the dialog until NONE ... */
pspmem_dialog_end();
```

Link with `-lpspmem -lpspge -lpsppower`. Here is what MEMMAP builds 2 and 4 measured on a PSP-3008 (fw 6.61, ARK, 333/166):

- **Sleep:**
  - the power callback reports the POWER switch (bit 0x80000000) first, and pspmem gives the block back right there;
  - SUSPENDING follows 150–200 ms later; `scePowerIsRequest()` only turns 1 at SUSPENDING, which is too late as a signal;
  - after RESUME_COMPLETE, pspmem takes the block back about 250 ms later;
  - the volatile contents are lost, because the kernel saves VRAM there; the scratchpad and VRAM keep theirs.
- **Dialogs:**
  - with `pspmem_dialog_begin()` before `InitStart`, the message dialog was visible after 496 ms;
  - opened over a held block, it waited in INIT and appeared 0.5 s after the release;
  - `pspmem_dialog_end()` took the block back at once.
- **The partition 5 trap:** one user-mode `sceKernelAllocPartitionMemory(5, ...)`, even freed at once, left every sceUtility dialog stuck in INIT until the program exited. pspmem never does this.
- **Speed:**
  - volatile memory is as fast as the heap (cached reads 235 MB/s);
  - the scratchpad's uncached latency is 46 ns, against 170 ns for DDR;
  - VRAM reads at 43.5 MB/s uncached from the CPU, and DMA RAM→VRAM runs at 344 MB/s.
- **Heap reserve:** in today's pspsdk any negative `PSP_HEAP_SIZE_KB` leaves only `PSP_HEAP_THRESHOLD_SIZE_KB` (default 512 KB) outside the heap, so declare the threshold for a real reserve. With ARK's "Use Extra Memory" at MAX, partition 2 is 51 MB (heap ~48 MB with a 4 MB reserve); without it, 24 MB.

The API, the rules and every number are in [docs/pspmem.md](docs/pspmem.md). The measurements come from MEMMAP in [PSPBench](https://github.com/SandstoneDev/PSPBench), which also has the research notes and raw logs.

To run the demo, copy `dist/PSPMEMDEMO` to `PSP/GAME/` and launch **pspmem Demo b1 - extra memory**. The screen shows each kind and the state of the volatile block.

1. Press **Cross** for a system message dialog wrapped in `pspmem_dialog_begin` / `end`.
2. Slide POWER up briefly, then wake the PSP. The volatile cache is lost and rebuilt, while the scratchpad and VRAM blocks are kept.
3. Press **Start** to exit.

## Use in your application

Follow the [integration guide](docs/integration.md) for Make and CMake examples and hardware checks. [AGENTS.md](AGENTS.md) gives coding agents the integration workflow. For general PSP development and toolchain setup, see [psp-developer](https://github.com/SandstoneDev/psp-developer).

Add `lib/` to your include and library paths, include `sdbg.h` and link with `-lsdbg`. Ship `sdbg.prx` alongside the matching application. Pass absolute PSP device paths and a build identifier to `sdbg_init`. A return of 1 means the PRX started. The handler count is recorded in `ARMED.TXT` beside the report.

```c
sdbg_cfg config = {0};
config.enable = 1;
config.build = 1;
config.prx_path = "ms0:/PSP/GAME/MYAPP/sdbg.prx";
config.report_path = "ms0:/PSP/GAME/MYAPP/CRASH.TXT";
sdbg_init(&config);

/* Run your application here. */

sdbg_shutdown();
```

Call `sdbg_shutdown` on every normal exit before `sceKernelExitGame`. Pass completed diagnostic log lines to `sdbg_log_append`. Keep the corresponding linker map with each build.

The firmware can report its own exception context for a user-thread fault. SandstoneDebug then inspects the stack of the thread that called `sdbg_init` to recover candidate application frames. Treat those frames as leads. Crash reports can include memory windows and application log text. Review them locally before sharing.

See [LICENSE](LICENSE) and [NOTICE](NOTICE) for the source terms and credits.
