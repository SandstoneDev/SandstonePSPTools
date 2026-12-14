# Profiler v2: kernel items, the write table for the owner's approval

**Кратко по-русски.** Два ядерных пункта профайлера:
- **K1 — аппаратные счётчики ALLEGREX.** Нужна одна запись в железо: бит включения 0xBC400000. Ту же запись уже
  делает sdbg.prx. Плюс чтение 20 слов 0xBC400000–0xBC40004C. Слово 0x50 не читаем никогда, при выходе
  возвращаем исходное значение.
- **K2 — сэмплер PC в ядре.** Записей в регистры железа нет совсем. Только регистрация обработчика таймера через
  API прошивки и чтение памяти ядра: кадр контекста прерывания. Первым идёт шаг-разведка, который только
  выясняет смещение.

Ничего из этого не трогает flash, NAND, IdStorage, IPL и syscon. **2026-12-09: K1 и K2a одобрены владельцем и собраны
(PSPBench PROFK1, PROFK2A b1), на железе ещё не запускались. K2b не одобрен и не собран.**

Status (2026-12-10): **K1 and K2a approved and built**. PROFK1 b1 and PROFK2A b1 ran on a PSP-1000 (research section
11n). PROFK1 b2 (kernel half unchanged; b1's power-off was an FPU trap in its own test code) ran clean on **both**
consoles, the PSP-1000 and the PSP-3008, and K2a ran on the PSP-3008 too: every tested counter is where the pspsdk
order puts it. **K2b is not approved and not built.** PSPBench `profk/README.md` holds the run
instructions and the access list of the built code.

Two delivery changes from the plan below. The accesses themselves are unchanged.
- **K1 has no PRX.** The three kernel functions live in the EBOOT and run through ARK's kubridge `kuKernelCall`,
  the mechanism MEBENCH and CMPBENCH used on both consoles.
- **K2a has a PRX but no syscall exports.** A user module cannot import from a PRX loaded after it (sdbg.prx:
  8002013A / 8002013C), so `module_start` writes the addresses of `k2a_start`, `k2a_stop` and `k2a_read` into the
  EBOOT's block, and the EBOOT calls them through `kuKernelCall`.
- K2a also keeps three register reads that the plan described only as "the frame": the CPU's own CP0 EPC, Status
  and Cause, and CP0 control register 14. All are register reads, no writes.

The disassembly of both builds was checked:
- K1 writes only 0xBC400000 and reads 0xBC400000–0xBC40004C;
- the PRX has no `mtc0`, no `ctc0` and no 0xBC…/0xBFC… address.

The plan, as approved, follows. This document lists every hardware write, kernel memory access and firmware call
the kernel half makes. User-mode PROFCAL and PROFV2 are unaffected.

## Common frame

- **Delivery**: a small kernel PRX, `sprofk.prx`, next to the EBOOT. It is loaded the way `sdbg.prx` already is
  (`sceKernelLoadModule` into a kernel partition, see `lib/sdbg.c`; an earlier version of this table said kubridge
  `kuKernelLoadModule`, which sdbg does not use), and unloaded at exit.
- **Interface**: one syscall export per item, called from the user library. `kuKernelCall` costs 124 µs per call
  [M MEBENCH] and is not used on any hot path.
- **Scope**: only the registers and memory named below.
  - No writes to flash, NAND, IdStorage, IPL, syscon, the PLL or the clock dividers (0xBC10xxxx, 0xBC20xxxx).
  - No writes to GE registers.
- **Rollback**: every item has a stop routine that restores what it changed. It runs at `sprof_shutdown`, on the
  exit callback, and at `module_stop`.
- **Worst case**: a fault or a hang in kernel code. Pulling the battery clears it. Nothing here writes persistent
  storage, so nothing can brick the console.

## K1. ALLEGREX performance counters (0xBC400000)

What it gives, per frame or per coarse zone:
- cycles;
- memory, internal, FPU and VFPU stall cycles;
- cached and uncached loads and stores;
- I-cache misses, D-cache misses, D-cache writebacks;
- COP0, FPU and VFPU instruction counts.

It answers "is this zone memory-bound?" directly.

| # | Access | Address | Value | When | Restore |
|---|---|---|---|---|---|
| K1-R0 | read | 0xBC400000 (enable) | — | `sprofk` start: keep the original value | — |
| K1-W1 | **write** | 0xBC400000 (enable) | 1 | `sprofk` start, once, after K1-R0 | K1-W2 |
| K1-R1 | read | 0xBC400000 … 0xBC40004C (20 words) | — | per call of `sprofk_read(out[20])`: at frame boundaries, or at the boundaries of zones the user marks for counters | — |
| K1-W2 | **write** | 0xBC400000 (enable) | the value read in K1-R0 | `sprofk` stop, exit callback, `module_stop` | — |

**Never accessed:**
- 0xBC400050, read or write. Reading it killed the reading kernel thread on its first tick on a PSP-3000 (sdbg.prx
  history).
- Any counter register, for writing. Nothing is cleared: windows are differences of snapshots, the method sdbg.prx
  settled on after zeroing corrupted a second reader.

**Precedent on hardware:** `sdbg.prx` performs K1-W1 and K1-R1 (20 words) every 50 ms on a PSP-3000, from its
kernel thread. It does not keep the original value: on exit it writes 0 to 0xBC400000 instead of restoring it
(`prx/sdbg_prx.c`). PROFK does K1-R0 and restores the original value (K1-W2).

**First test (PROFK K1):** identify each register with known loads, each alone:
- N L1 hits;
- N DDR misses (a pointer chase);
- N uncached loads and stores;
- N VFPU and N FPU instructions;
- sleep.

The pspsdk and PSPTEK orders disagree by one register, so no counter is labelled before this test.
Pass: each register moves only under its own load, by the expected amount ±2%.

## K2. Kernel PC sampler

What it gives: the real interrupted PC (and `ra`) of whatever runs, with no `-finstrument-functions` and no
recompilation:
- game code;
- libraries;
- firmware code, which shows as `<kernel>`.

It complements the user-mode shadow-stack sampler, which only sees instrumented code.

| # | Access | Target | When | Undo |
|---|---|---|---|---|
| K2-C1 | firmware call | `sceKernelCreateVTimer`, `sceKernelSetVTimerHandler` (kernel-mode handler), `sceKernelStartVTimer`: the same API the user sampler uses, from kernel mode | `sprofk_sampler_start(period)` | K2-C2 |
| K2-R1 | **kernel memory read** | the interrupt context frame of the interrupted thread, inside the interrupt manager's save area (uOFW `interruptman/start.S`: the frame addressed through the kernel stack pointer the entry code loads from CP0 control register 14); the saved EPC and `ra` words | in the handler, each sample | — |
| K2-W1 | memory write | the PRX's own sample ring (kernel heap of `sprofk.prx`) | in the handler | freed at stop |
| K2-W2 | memory write | the user buffer passed to `sprofk_sampler_read(buf, n)`, checked with a user-range test first | syscall | — |
| K2-C2 | firmware call | `sceKernelStopVTimer`, `sceKernelCancelVTimerHandler`, `sceKernelDeleteVTimer` | stop, exit, `module_stop` | — |

There are **no hardware register writes in K2.**

**The risk is K2-R1's offsets.** They are firmware-specific (6.61) and not documented. A wrong offset reads the
wrong word, which gives a wrong PC but no fault, as long as every read stays inside the frame. So K2 goes in two
builds:
1. **K2a, discovery, read-only.** The handler copies 64 words of the frame (and nothing else) into the ring while
   the main thread runs a tight loop at a known address range.
   - The PC finds the word that always lies in that range: the EPC offset.
   - Its neighbour holding the caller's return address is `ra`.
   - Every read is bounds-checked against kernel RAM (0x88000000–0x88800000) before it happens.
2. **K2b, the sampler**, with the offsets fixed from K2a.
   - Test PROFK K2: hot loops at known addresses with known shares, a syscall-heavy loop, an interrupts-disabled
     region.
   - Pass: shares within ±1/√k, syscall time as `<kernel>`, no fault in 10 minutes, per-sample cost reported.

## What the owner approves

1. K1: the two writes K1-W1 / K1-W2 to 0xBC400000 and the reads 0xBC400000–0xBC40004C.
2. K2a: the read-only discovery of the context frame (no hardware writes).
3. K2b: after K2a's result is reported, the sampler with the found offsets.

Each step is a separate build. Its exact code and the list above go to the owner before it is deployed.

## K2b proposal after K2a (2026-12-10, NOT approved, nothing built)

K2a (research section 11n) found the interrupted context: CP0 control register 14 points to the interrupted
thread's saved context. Its word 14 is EPC, 13 Status, 16 Cause, 45 `$sp`, 47 `$ra`. The CPU's own EPC equals word
14 in every sample.

| # | access | target | when | undo |
|---|---|---|---|---|
| K2b-C1 | firmware call | the same VTimer calls as K2a | `sprofk_start(period, ring)` | K2b-C2 |
| K2b-R1 | **read only** | CP0 EPC ($14) and control register 14; then 5 words of the context: +0x34 (Status), +0x38 (EPC, a cross-check), +0x40 (Cause), +0xB4 (`$sp`), +0xBC (`$ra`), only if [c14, c14 + 0xC0) lies in 0x88000000–0x88800000 | handler, per sample | — |
| K2b-W1 | memory write | a ring in the EBOOT's memory: 6 words per sample (time, EPC, `$ra`, `$sp`, c14, Status/Cause bits), range-checked once at start and kept inside it | handler | stop |
| K2b-C2 | firmware call | the same stop calls as K2a | stop, HOME exit, `module_stop` | — |

- Writing straight into the EBOOT's ring saves a `kuKernelCall` (129 µs) per frame. That ring write is the one
  difference from the K2 plan, which had a ring in the PRX and a copy call. The ring is a buffer the EBOOT
  allocates.
- The thread comes from c14, which is constant per thread, and from `$sp` against each registered thread's stack.
- Test (PROFK2B), as planned:
  - hot loops at known addresses with known shares, a syscall-heavy loop, an interrupts-disabled region, and a
    THREADS-like case (the wake bias of the user sampler);
  - pass: shares within ±1/√k, syscall time as `<kernel>`, no fault in 10 minutes, per-sample cost reported.
- No hardware register is written.

## K3 status (2026-12-10)

- **Approved:** by the owner, active since TPROF b3 passed on the PSP-1000 and the PSP-3008.
- **Access table:** the header of `profiler/sprof2_hw.c` lists every K3 access (it comes from a separate kernel-research project, not published).
- **Implementation:** `profiler/sprof2_hw.c`, under the owner's strict suspend/resume rule.
- **Kernel accesses:** exactly the K3 rows and K1-R0/W1/W2.
  - The kernel-snapshot fallback (K1-R1 once per frame) was removed in PROFV2 build 7 (research section 11p): no
    path calls the kernel per frame.
  - After `k_close` (K3-W2), 0xBC000030 is read back once for the log, as TPROF's W4 did.
- **Check:** `tools/hwcheck.py` runs on every PROFV2 build.
- **Status:** PROFV2 b7 (fallback removed) passed every window test (H1–H5, H7) on the PSP-1000 and on the PSP-3008.
