# Working with SandstonePSPTools

SandstoneDebug is a library for diagnosing an application's own PSP homebrew builds. Read the [integration guide](docs/integration.md), the public [C header](lib/sdbg.h) and the [standalone example](examples/debug-demo/main.c) before wiring it into another project.

## Integrating into a consumer

1. Identify the consumer's PSP build target, application thread, logger, writable device path, packaging step and all normal exit paths. Check whether the project already owns a crash handler or uses PSPLink. Use one exception handler setup per debug run.
2. Pin one revision of SandstonePSPTools. Build `libsdbg.a` and `sdbg.prx` together with `make debug`. Use the same pair when deploying. Keep the consumer's license notices.
3. Put the integration behind the consumer's existing debug build option. Link the library on that path. Call `sdbg_init` on the main application thread after paths and logging are ready. Treat an unavailable catcher as a diagnostic status and let the app continue.
4. Feed complete, non-sensitive diagnostic lines into `sdbg_log_append`. Sanitize before writing to the ring. Keep one path for routing each line and preserve the consumer's logging and synchronization.
5. Run `sdbg_shutdown` on the application's normal exit path before firmware exit. Route the exit callback into that path. Keep deliberate fault tests in a separate demo or development-only mode.

## Integrating the profiler

Read the [profiler guide](docs/profiler.md) and the [profiler demo](examples/profiler-demo/main.cpp). Use static labels and one set of frame hooks on the rendering thread. When GE markers are enabled, check existing GU callbacks and the reserved signal range before installing the profiler. Take captures between frames and validate the resulting trace with the converter before interpreting it.

For GE load, read [docs/gesamp.md](docs/gesamp.md). Include `profiler/gesamp.mk` and remove any wraps of `sceGeListUpdateStallAddr`, `sceGeListEnQueue` or `sceGeListEnQueueHead` that the application defines itself. Use polling (`busy_pct`) only when the GE is the bottleneck, and the replay probe for CPU-starved frames. Check `gesamp_status()` on hardware: WRAPS, STALL_SEEN and FINISH_SEEN must be set.

## Integrating pspmem

Read [docs/pspmem.md](docs/pspmem.md) and the [demo](examples/pspmem-demo/main.c).

1. Set `vram_reserved` to the VRAM the consumer's frame and depth buffers really use.
2. Put only rebuildable data in `PSPMEM_VOLATILE`. Rebuild it on `PSPMEM_EV_REGAINED` or on a changed `pspmem_volatile_generation()`.
3. Call `pspmem_poll()` once per frame, in dialog loops too. Access volatile blocks only inside `pspmem_volatile_enter()` / `leave()`.
4. Wrap every sceUtility dialog (savedata, OSK, message, netconf) in `pspmem_dialog_begin()` / `pspmem_dialog_end()`. Remove any `sceKernelAllocPartitionMemory(5, ...)` from the consumer: it leaves every later dialog stuck in INIT.
5. If the consumer already locks the volatile block itself, use one owner only. Call `pspmem_shutdown()` on every exit path. Test sleep and every dialog on a real PSP, because PPSSPP does not show either failure.

## Verify and report

1. Build from a clean source checkout with an official PSPDEV toolchain. Review compiler, linker and import-fixup output. Preserve the linker map with its build ID.
2. Confirm the deployed `EBOOT.PBP` and `sdbg.prx` against the artifacts you built. Check `ARMED.TXT` for positive handler registration and watcher startup. An init return of 1 confirms module startup only.
3. On hardware, test normal exit, relaunch, and a deliberate fault in the standalone example. Check the log tail and symbolize the report with the matching map. Record the PSP model and firmware. Treat emulator results as smoke checks.
4. Keep generated reports, maps, binaries and local configuration outside source control. Audit the exact public tree and any release files for local paths and private data before publishing. Review crash reports locally before sharing them.

Use the [psp-developer skill](https://github.com/SandstoneDev/psp-developer) for PSPSDK setup and hardware testing.
