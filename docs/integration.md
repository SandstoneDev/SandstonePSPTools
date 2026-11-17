# Integrate SandstoneDebug into your PSP homebrew

Build the library and kernel module from the same revision.

```sh
make debug
```

## Build and deploy

For a PSPSDK Makefile, set the directory relative to your project and add these before including `build.mak`.

```make
SANDSTONE_DEBUG ?= third_party/SandstonePSPTools
INCDIR += $(SANDSTONE_DEBUG)/lib
LIBDIR += $(SANDSTONE_DEBUG)/lib
LIBS += -lsdbg
```

For CMake, build the dependency with `make debug` before linking the PSP target. Point `SANDSTONE_DEBUG_ROOT` at that checkout.

```cmake
target_include_directories(my_app PRIVATE "${SANDSTONE_DEBUG_ROOT}/lib")
target_link_libraries(my_app PRIVATE "${SANDSTONE_DEBUG_ROOT}/lib/libsdbg.a")
```

Copy `sdbg.prx` beside the consumer's EBOOT when packaging its debug build. Preserve the linker map from the EBOOT's ELF using `-Wl,-Map,my_app.map`. Record the build identifier with the map and both artifacts.

## Wire the application lifecycle

- Initialize once on the application thread whose stack you want to inspect. Pass the PRX path, a writable PSP path for the report and the build number. Use the application's existing device and state paths. For an ISO build the writable report path must point to writable storage.
- Use the application's log sink for `sdbg_set_log` if you want the library's diagnostics in its log. Append complete lines with `sdbg_log_append` after formatting. Omit credentials and other sensitive fields before these lines reach the crash ring.
- Call `sdbg_refresh_display` from the application thread after changing the LCD mode or switching to different buffers. For a renderer that swaps buffers, refresh after presenting a frame. The reporter uses the last valid visible and queued VRAM buffers. Invalid or unsupported displays still allow file reports.
- Use `sdbg_watch_thread` to register worker thread IDs and `sdbg_stack_report` to inspect stack headroom. Call `sdbg_mark` for debug milestones when investigating freezes. See [sdbg.h](../lib/sdbg.h) for signatures and limits.
- Call `sdbg_shutdown` before firmware exit. Have the HOME callback signal the application's normal exit flow so START and HOME both use the same teardown.

## Read the results

Confirm an `ARMED.TXT` from the current run with a positive `ARMED` count and a successful `WATCH` startup. A normal exit should report the number of released handlers. When testing the fault path, use the [standalone demo](../README.md#run-the-standalone-example) first.

```sh
python3 tools/symbolicate.py CRASH.TXT my_app.map
```

Use the matching map. A firmware exception can leave candidate application addresses on the stack, so corroborate them with the last log lines and your reproduction. Keep raw reports private until you have reviewed their memory windows and log tail.

For toolchain setup and a hardware validation workflow, see the [psp-developer skill](https://github.com/SandstoneDev/psp-developer). Coding agents can follow [AGENTS.md](../AGENTS.md).
