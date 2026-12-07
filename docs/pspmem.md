# pspmem: the extra memory a user-mode PSP program can get

A PSP homebrew or port usually stops at the newlib heap. User mode can safely use three more kinds of memory. Without kernel code they add about **5.2 MB**:

- the 4 MB volatile block;
- the VRAM above the frame buffers;
- the 16 KB scratchpad.

`pspmem` (`memory/pspmem.h`, `memory/pspmem.c`) hands out all four kinds through one allocator. It also gives the volatile block back to the system whenever the system needs it.

Status: verified on a PSP-3008 (firmware 6.61, ARK, 333/166) by MEMMAP build 4 (2026-12-07). Build 2 showed the same sleep behaviour. MEMMAP is in [PSPBench](https://github.com/SandstoneDev/PSPBench) under [`memmap/`](https://github.com/SandstoneDev/PSPBench/tree/main/memmap). Its research notes give a source for every claim, and the raw hardware logs are there too. This page gives the library, the rules and the numbers a program needs.

| Kind | Size | Where | Survives sleep | Survives a system dialog |
|---|---|---|---|---|
| `PSPMEM_HEAP` | partition 2 minus the reserve | newlib `memalign` / `free` | yes | yes |
| `PSPMEM_VOLATILE` | 4 MB | 0x08400000, `sceKernelVolatileMemTryLock` | **no**, contents lost | **no**, contents lost |
| `PSPMEM_SCRATCH` | 16 KB, opt-in | 0x00010000 | yes | not tested |
| `PSPMEM_VRAM` | 2 MB minus `vram_reserved`: 1.2 MB after a 16-bit double buffer + depth | 0x04000000 + `vram_reserved` | yes | yes in MEMMAP's tests (0x110000–0x1FFFFF unchanged) |

## Build

Run `make memory` with PSPDEV on PATH. It writes `memory/libpspmem.a`. `make memory-demo` also builds the [demo](../examples/pspmem-demo) into `dist/PSPMEMDEMO`.

```make
SANDSTONE_TOOLS ?= third_party/SandstonePSPTools
INCDIR += $(SANDSTONE_TOOLS)/memory
LIBDIR += $(SANDSTONE_TOOLS)/memory
LIBS += -lpspmem -lpspge -lpsppower
```

For CMake, build the archive first.

```cmake
target_include_directories(my_app PRIVATE "${SANDSTONE_ROOT}/memory")
target_link_libraries(my_app PRIVATE "${SANDSTONE_ROOT}/memory/libpspmem.a" pspge psppower)
```

The library is C and works from C++ (the header has `extern "C"`).

## Use

```c
#include "pspmem.h"

static void on_mem(uint32_t ev, void *arg)      /* called from pspmem_poll(), in your thread */
{
	if (ev & PSPMEM_EV_REGAINED) { /* the volatile block is back, empty: rebuild your cache */ }
}

pspmem_config cfg = {0};
cfg.flags = PSPMEM_USE_SCRATCH;                 /* the scratchpad is opt-in */
cfg.vram_reserved = 0xCC000;                    /* VRAM bytes your frame and depth buffers use */
cfg.notify = on_mem;
pspmem_init(&cfg);                              /* TryLock of the volatile block, arenas, power callback */

void *tex   = pspmem_alloc(PSPMEM_VRAM, 256 * 1024, 16);
void *cache = pspmem_alloc(PSPMEM_VOLATILE, 3 << 20, 64);   /* a CACHE: data you can rebuild */
void *hot   = pspmem_alloc(PSPMEM_SCRATCH, 4096, 64);

for (;;) {                                      /* the frame loop */
	pspmem_poll();                              /* every frame */
	if (pspmem_volatile_enter() == 0) {         /* held: touch the volatile blocks, briefly */
		/* ... use cache ... */
		pspmem_volatile_leave();
	}                                           /* else: skip the work or use a fallback */
	/* ... */
}

/* every sceUtility dialog: savedata, OSK, message, netconf ... */
pspmem_dialog_begin();                          /* BEFORE sceUtility*InitStart */
/* ... run the dialog until its status is back to NONE, with pspmem_poll() every frame ... */
pspmem_dialog_end();                            /* takes the block back at once */

pspmem_free(hot); pspmem_free(cache); pspmem_free(tex);
pspmem_shutdown();                              /* before sceKernelExitGame */
```

## Rules

1. **The volatile block is a cache, never the only copy of anything.** The system takes it back before every sleep and for every system dialog. Each time, its contents are gone. Keep only data there that you can drop and rebuild: decoded audio, a texture or level cache, scratch buffers. Never store game state, save data or anything the player made there.
2. **Call `pspmem_poll()` once per frame**, in dialog loops too. It returns the `PSPMEM_EV_*` bits of what happened and calls `notify` with the same bits. Only `pspmem_poll()` takes the block back after a sleep.
3. **Touch volatile blocks only between `pspmem_volatile_enter()` and `pspmem_volatile_leave()`.** `enter()` returns < 0 when the block is not held. Keep the section short, because a sleep waits until you leave it. Do not nest `enter()` calls, and do not call `pspmem_dialog_begin()` or a blocking function inside the section.
4. **Rebuild on `PSPMEM_EV_REGAINED`**, or whenever `pspmem_volatile_generation()` differs from the value you saw when you filled the block. The blocks keep their addresses; only their contents are gone.
5. **Wrap every sceUtility dialog in `pspmem_dialog_begin()` / `pspmem_dialog_end()`.** Call `begin` before `InitStart` and `end` once the status is back to NONE. The dialog needs the volatile block and waits for it in INIT.
6. **Never allocate in partition 5 directly.** A user-mode `sceKernelAllocPartitionMemory(5, ...)` is allowed, but even a block freed at once leaves **every** sceUtility dialog stuck in INIT until the program exits (see the trap below). Reach the volatile area only through `sceKernelVolatileMemTryLock`, which is what pspmem does.
7. **Set `vram_reserved` to what your frame buffers really use.** The default 0xCC000 is two 16-bit 480×272 buffers at stride 512 plus a 16-bit depth buffer. Two 32-bit buffers plus depth use 0x154000.
8. **Call `pspmem_shutdown()` on every exit path** before `sceKernelExitGame()`. It removes the power callback, ends its thread and unlocks the block.

## API

| Call | What it does |
|---|---|
| `int pspmem_init(const pspmem_config *cfg)` | Sets up the arenas, TryLocks the volatile block (never the blocking Lock) and starts the power-callback thread (`pspmem_cb`, priority 0x11). `NULL` = defaults. Returns 0, or < 0 if called twice. |
| `uint32_t pspmem_poll(void)` | Once per frame. Gives the block back at the first sign of a sleep and TryLocks it again once the sleep is over. Returns `PSPMEM_EV_*` bits, 0 if nothing happened. |
| `void *pspmem_alloc(kind, size, align)` | `align` 0 = 16; any power of two. `NULL` when the kind is unavailable or full. VOLATILE blocks can be allocated while the block is not held. |
| `void pspmem_free(void *p)` | Any pointer from `pspmem_alloc`, or `NULL`. |
| `pspmem_free_bytes(kind)`, `pspmem_largest(kind)`, `pspmem_kind_of(p)` | Free bytes, largest free block (0 for HEAP), the kind a pointer belongs to. |
| `pspmem_volatile_enter()` / `leave()` | The volatile critical section (rule 3). |
| `pspmem_volatile_generation()`, `pspmem_volatile_held()`, `pspmem_volatile_state()` | Changes every time the contents were lost; held now or not; why not (`PSPMEM_VOL_*`). |
| `pspmem_dialog_begin()` / `pspmem_dialog_end()` | Around a system dialog (rule 5). `begin` returns the Unlock rc. `end` returns the TryLock rc; if the dialog still holds the block, `pspmem_poll()` retries. |
| `pspmem_volatile_release()` / `reacquire()` | Give the block back on purpose, and take it again. |
| `pspmem_report(buf, len)` | One line per kind, for a log or a debug screen. |
| `pspmem_get_stats()`, `pspmem_trace_read()` | Counters, and a 64-entry history of callbacks, requests, unlocks and TryLocks with their times and return codes. |
| `void pspmem_shutdown(void)` | Unlocks, removes the callback; all arena blocks become invalid. |

Flags: `PSPMEM_USE_SCRATCH` (hand out the scratchpad), `PSPMEM_NO_VOLATILE` (never lock the block), `PSPMEM_NO_SUSPEND_CB` (no power callback; only `pspmem_poll()` gives the block back; not tested on hardware).

Events: `PSPMEM_EV_LOST` (given back, contents gone), `PSPMEM_EV_REGAINED` (held again, rebuild), `PSPMEM_EV_SUSPEND_REQ` (a sleep or standby request is pending), `PSPMEM_EV_RESUMED` (the PSP woke up since the last poll).

Details:
- Every pointer is at least 16-byte aligned. The VOLATILE, SCRATCH and VRAM arenas are first fit, at most 64 blocks each, and free blocks merge with their neighbours.
- The arena tables live in the program's RAM, never inside an arena. A lost volatile block therefore loses data, never the bookkeeping.
- `pspmem_alloc` and `pspmem_free` take a semaphore and can be called from any thread. Call `pspmem_poll()` from one thread.
- VRAM pointers are cached addresses (0x04xxxxxx). After CPU writes, write the D-cache back before the GE reads them. GU buffer calls such as `sceGuDepthBuffer` want the offset `p - 0x04000000`.
- The scratchpad address 0x00010000 is cached too: a store is not visible through 0x40010000 until a writeback.

`pspmem_report()` on the PSP-3008 (MEMMAP build 4, nothing allocated):

```
HEAP     newlib arena 2052 KB, in use 2048 KB, free 3 KB
VOLATILE 4096 KB @08400000: 0 used, free 4096 KB, max 4096 KB, held g1
SCRATCH  16 KB @00010000: 0 used, free 16 KB, max 16 KB
VRAM     960 KB @04110000: 0 used, free 960 KB, max 960 KB
```

MEMMAP reserved 0x110000 bytes of VRAM for its own screens, hence 960 KB.

## Hardware results (PSP-3008, fw 6.61, ARK, 333/166)

Measured on a PSP-3008 by MEMMAP builds 1, 2 and 4. The CPU measured 330 MHz at the 333 setting. Logs: `results/memmap/` in PSPBench.

### Sleep

Here is what happened when the POWER switch was slid while pspmem held the block (build 4; build 2 agrees):

| Time | Event |
|---|---|
| 0 ms | The power callback arrives with the POWER_SWITCH bit (0x80000000). pspmem gives the block back in that callback: Unlock rc 0. |
| +150 ms | SUSPENDING (build 2: +200 ms). Only now does `scePowerIsRequest()` turn 1, which is too late to serve as the early signal. |
| resume | RESUME_COMPLETE. The request clears 15 ms later. |
| +265 ms after RESUME_COMPLETE | `pspmem_poll()`'s TryLock returns 0 (build 2: +255 ms). pspmem waits 250 ms after the request ends before it tries. |

After the sleep:
- the volatile block had lost every word: 262144 of 262144 differed, because the kernel saves the GE eDRAM there;
- the scratchpad (16 KB) and a VRAM block (256 KB at 0x04110000) kept every word.

In build 1 the library reacted only to SUSPENDING, which never came while it held the block. The PSP did not sleep at all. Since build 2 the library gives the block back at the switch bit.

### System dialogs

| Case | Result |
|---|---|
| `pspmem_dialog_begin()` before `sceUtilityMsgDialogInitStart` | The dialog was visible 496 ms after InitStart and closed normally. `pspmem_dialog_end()` took the block back at once (TryLock rc 0). |
| InitStart while pspmem held the block | The dialog waited in INIT. 3 s later the test called `pspmem_dialog_begin()`, and the dialog appeared 0.5 s after the release (at 3505 ms). `pspmem_dialog_end()` then got the block back at once. |

Do not rely on the second case. Always call `pspmem_dialog_begin()` first.

### The partition 5 trap

The volatile area is partition 5. User mode may call `sceKernelAllocPartitionMemory(5, ...)`, but it must not. MEMMAP build 3 bisected the cause of a message dialog that stayed in INIT:

- the unchanged pspsdk `msgdialog` sample showed its dialog;
- the same sample with one partition 5 allocation, freed at once, never showed it. It stayed in INIT, Abort returned 0x80110001, a TryLock returned 0x802B0200 (the dialog held the block), and every later `InitStart` of that launch returned 0x80110001.

Not the cause: heap size, free memory (42 MB free), frame buffer format, VRAM contents, MEMSIZE, a CFW plugin. Why a freed block breaks the dialog is not established. PPSSPP shows the dialog in every case, so test this on a PSP.

pspmem has never allocated in partition 5.

### Sizes and speeds

Build 4 at 333 MHz:

| Memory | Read cached | Read uncached | Write cached / uncached | Latency cached / uncached | DMA in / out |
|---|---|---|---|---|---|
| heap (1 MB) | 235.0 MB/s | 34.0 MB/s | 169.8 / 212.0 MB/s | 218.6 / 169.9 ns | 195.9 MB/s |
| volatile (1 MB) | 235.0 MB/s | 33.9 MB/s | 169.8 / 212.0 MB/s | 218.6 / 169.9 ns | 195.6 / 195.7 MB/s |
| VRAM (960 KB) | 275.2 MB/s | 43.5 MB/s | 220.4 / 160.8 MB/s | 130.8 / 106.3 ns | 344.0 / 474.2 MB/s |
| scratchpad (16 KB) | 563.1 MB/s | 97.4 MB/s | 386.2 / 161.5 MB/s | 111.0 (cold) / **45.8** ns | 170.7 / 227.6 MB/s |

- The volatile block reads exactly like the heap: it is the same DDR. `sceDmacMemcpy` to and from it works.
- The scratchpad's uncached latency (46 ns) is a quarter of uncached DDR (170 ns). Its cached reads are as fast as the L1. It is 16 KB, so use it for hot tables, not megabytes.
- VRAM:
  - CPU reads through the uncached view are slow (43.5 MB/s); DMA RAM→VRAM runs at 344 MB/s.
  - CPU access to VRAM also slows a drawing GE (PSPBench MEMBENCH).
  - Use it for textures the GE samples and for staging.
- Free VRAM of the 2 MB, 480×272 at stride 512:

  | Frame buffers | Free |
  |---|---|
  | 16-bit ×2, no depth | 1,540,096 B |
  | 16-bit ×2 + 16-bit depth (`vram_reserved` default) | **1,261,568 B (1.2 MB)** |
  | 32-bit ×2 + 16-bit depth | 704,512 B |

### The heap and its reserve

- In today's pspsdk (libcglue `_sbrk`), **any** negative `PSP_HEAP_SIZE_KB` means "the largest free block minus `PSP_HEAP_THRESHOLD_SIZE_KB`". The threshold defaults to 512 KB. `PSP_HEAP_SIZE_KB(-1)` and `PSP_HEAP_SIZE_KB(-4096)` therefore both leave 512 KB.
- Thread stacks, file buffers and every `sceKernelAllocPartitionMemory` come out of that reserve. 512 KB is often too little.
- For a real reserve, declare the threshold:

```c
PSP_HEAP_SIZE_KB(-4096);
PSP_HEAP_THRESHOLD_SIZE_KB(4096);   /* this line sets the reserve: 4 MB stay outside the heap */
```

MEMMAP measured exactly 4 MiB left in partition 2 with the heap full.

### ARK "Use Extra Memory"

| ARK setting | Partition 2 | Heap with the 4 MB reserve above |
|---|---|---|
| "Use Extra Memory" at MAX | 53,477,376 B = 51 MB | 48,283,648 B (~48 MB) |
| off | 25,165,824 B = 24 MB | 20,045,824 B (~20 MB) |

51 MB is what ARK-4's source predicts. pspsdk's `build.mak` writes MEMSIZE into PARAM.SFO by default; `PSP_LARGE_MEMORY = 1` makes it explicit. The CFW decides at launch, so measure the partition size at run time and do not assume it.

## Sources

- [PSPBench](https://github.com/SandstoneDev/PSPBench) `memmap/`: the MEMMAP program, `RESEARCH.md` (the sources and the reasoning behind each rule) and `README.md`.
- PSPBench `results/memmap/`: the hardware logs of builds 1, 2 and 4, and the dialog bisection logs.
- uOFW `src/kd/power/powerSwitch.c`: the suspend sequence and the volatile lock.
- pspsdk `src/libcglue/glue.c`: the heap size rule.
- ARK-4 `core/compat/psp/high_mem.c`: the 51 MB partition 2.

pspmem was first written for MEMMAP in PSPBench (MIT) by the same author. In this repository it is covered by [LICENSE](../LICENSE).
