# GESAMPV: hardware validation of the gesamp GE-load sampler

GESAMPV runs GE workloads whose busy time is known from an independent measurement, and compares each one with what [gesamp](../../docs/gesamp.md) reports. The patterns are copied from GEBENCH ([PSPBench](https://github.com/SandstoneDev/PSPBench), builds 1–5), which validated level 1 on a PSP-3008. PSPBench also ships this validator as `gesampv/`, with its own copy of the sampler.

Only numbers from a real PSP count. PPSSPP only shows that the program runs: its `sceGeDrawSync(1)` returns 3 for any active list, and its GE times are not real.

## Build

```sh
export PSPDEV=<your pspdev>; export PATH=$PSPDEV/bin:$PATH
make gesamp-validate            # from the repository root; writes dist/GESAMPV/EBOOT.PBP
```

## Hardware run (under a minute)

1. Copy `EBOOT.PBP` to `ms0:/PSP/GAME/GESAMPV/` on the Memory Stick.
2. Turn **off** any ARK CPU overclock plugin or setting. The run is at stock 333/166.
3. Launch **GESAMPV - GE load sampler validation** from the XMB.
   Do not press anything, and do not hold R: R keeps the clocks as they are.
4. The second line shows `running ...` with the current case. The screen does not show the drawings.
5. Wait for the last two lines: `done. log: gesamp_log.txt` and `SELECT = screenshot  START = run again  HOME = quit`.
6. Press **SELECT** once. The line `saved shotNNN.bmp` appears. That is the screenshot of the results table, written next to the EBOOT (480×272, 24-bit BMP).
7. Press HOME and exit.
8. Bring back two files from `ms0:/PSP/GAME/GESAMPV/`:
   - `gesamp_log.txt`. It grows: each run appends a `=== GESAMPV build N ===` block.
   - `shotNNN.bmp`.

The screenshot's number comes from one directory listing (`sceIoDopen`), not from probing names one by one. Every open on a Memory Stick costs about 15–18 ms (MSBENCH).

### What counts as success, by eye

- Line 2 says `wraps=1 stall=1 fin=1`. `wraps=0` means the build lost the stall fix, and nothing below is valid.
- Row **C0** (idle) shows `shd` ≈ 0, and row **C1** (saturated) shows `shd` ≈ 100.
- A row is green when `shd` is within ±5 points of `truth`, and yellow when it is not.
  - **C3raw** is expected to be yellow: it repeats GEBENCH's raw-stall-pointer failure.
  - **C6** and **C7** may be yellow: they test the known limits of the drain model.

## Cases

| ID | Workload | Truth from | Shows |
|---|---|---|---|
| C0 | idle 300 ms | 0 | no false busy |
| C1 | baked list ×400 | 100 | no false idle |
| C2 | 4 ms GE / 4 ms CPU spin | timestamps | duty cycle |
| C3 | 120 small strips (240 tris) per frame, 60 µs CPU spin after each draw, replay every 5th frame | baked frame | CPU-starved: where level 1 reads 0 |
| C3raw | C3 with raw libgu stall pointers | baked frame | the firmware quirk (expected 100% drawing) |
| C4 | C3 with 15 µs spin | baked frame | denser starvation |
| C5 | 40 big quads (240×136 px, fill-bound), 150 µs spin, replay every 5th frame | baked frame | fill-bound starved |
| C5d | C5 with 40 µs spin | baked frame | fill-bound, near saturation |
| C6 | 8 big quads, then 80 small strips, 40 µs spin, replay every 5th frame | baked frame | mixed costs; the drain comes from the last (small) draws |
| C6s | C6 plus a SIGNAL after the big quads | baked frame | a SIGNAL drain observation |
| C7 | C3 with 600 µs before `sceGuFinish` | baked frame | censored drain: FINISH exposed after the GE went idle |
| C8 | small and big alternating, 50 µs spin | baked per-type | attribution while starved (`m1 t/s` = small-strip share truth/sampled) |
| A9 | 64 small + 16 big, baked, saturated | baked per-type | attribution while saturated |

Columns:
- `truth` = frames × baked frame time / wall time. The draws run pipelined, as in a saturated list.
- `iso` = the same with each draw's *isolated* latency: one draw per list, timed from exposure to the FINISH callback, minus the latency of an empty list. If `iso` is much larger than `truth`, a starved GE pays a per-draw ramp that baked timing hides.
- `fe`, `sh`, `shd`, `ub` = the gesamp estimators (see `docs/gesamp.md`).
- `rp` = replay-probe estimate.
- `drn` = drain µs.

Cost sweep:
- configurations: priority 0x11 at 50, 100, 200, 500 and 1000 µs; level 1 only at 100 µs; and priority 0x30 (below main) at 100 µs;
- each one reports kHz, µs per sample, sampler CPU %, the slowdown of a fixed CPU loop, the change in GE throughput, and a 50% duty check (truth / fe).

Microscope:
- **X1**: SIGNAL → 24-big-quad block → SIGNAL → FINISH, all exposed at once.
  - If `sig1 − sig0` ≈ block time, the SIGNAL interrupt fires in execution order, after the preceding primitives.
  - If it is ≈ 0, the SIGNAL interrupt fires at fetch.
- **X2**: the block is exposed with a CALL, then a tight loop polls the state and the VADDR shadow.
  - `front-end stall at` is when the front end reached the stall address.
  - `last VADDR at` is when the shadow showed the last quad's address.
  - ≈ block time means the shadows follow execution; ≈ the stall time means they follow fetch.
- **X3**: per-draw isolated and pipelined µs.

## Results

PSP-3008, fw 6.61 ARK, 333/166, builds 1 and 2 (2026-12-05).

Files in `results/`:
- `gesamp_log_b1_b2.txt`: the stick log, byte-identical. Build 2 starts at line 29.
- `gesamp_log.txt`: build 1 only.
- `gesampv_psp3008_333.png`: build 1 screenshot.
- `gesampv_b2_psp3008_333.png`: build 2 screenshot, all rows green.

The table and its reading are in [docs/gesamp.md](../../docs/gesamp.md#hardware-results-psp-3008-fw-661-ark-333166-gesampv-build-2-2026-12-05). In short:
- The replay probe matched truth within +0.15…+0.91 points in all 9 frame cases (50 of 50 replays).
- `fe` was exact for idle, saturated and duty-cycle cases, and read 0 when the GE was starved.
- `sh`/`shd` were wrong in both builds.
- Attribution was wrong for fill-bound draws.
- SIGNAL fires at fetch and FINISH at completion.
- One sample costs ~23-24 µs of CPU.

Build 2 (run on hardware, 2026-12-05) changes these things:
- the exposure hook runs before the real stall update (fixes the drain pairing);
- it replays in every frame case;
- rows are coloured by RP (or `fe` for span cases);
- the module's defaults become the validated setup: 1000 µs, level 1 only (`classify_stalls` and `attribution` off).
  The accuracy suite still runs build 1's research setup (100 µs, both on), so its columns compare across builds.

On build 1's screen the colours follow `shd`, which is why most rows are yellow.

## Log format

`gesamp_log.txt` holds one `;`-separated row per case. Its columns include every estimator, the drain observations, the exposure counts, the replay results and the age histogram of STALLING samples since the last exposed primitive: buckets <8, 8–15, …, 4096–8191 µs and ≥ 8192 µs. From the histogram, `shd` can be recomputed offline for any drain threshold.
