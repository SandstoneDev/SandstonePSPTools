# SandstonePSPTools

SandstoneDebug is a diagnostics library for PSP homebrew. It installs a crash handler from a companion kernel PRX, records stack and thread status, keeps a tail of application log lines, and shows on-screen markers. The Python symbolizer maps application addresses in crash reports to functions in a GNU linker map.

SandstoneProfiler adds main-thread CPU zones, Graphics Engine markers, frame timings and captures for Perfetto. It has its own library and demo. See the [profiler integration guide](docs/profiler.md).

## Build

Install [PSPDEV v20261101](https://github.com/pspdev/pspdev/releases/tag/v20261101) or a compatible release and make sure its `bin` directory is on `PATH`. Run GNU Make from this directory on Linux or WSL. Python 3 is used for symbolization.

```sh
make
```

The build writes `lib/libsdbg.a`, `prx/sdbg.prx` and a ready-to-copy `dist/SANDSTONEDEBUG` folder. It also produces `examples/debug-demo/debug-demo.map`. Use `make debug` to build just the debugger library and PRX. The default build also produces `profiler/libsprof.a` and `dist/SANDSTONEPROFILER`.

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
