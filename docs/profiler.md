# Integrate SandstoneProfiler

SandstoneProfiler measures main-thread CPU scopes, Graphics Engine command markers, and the intervals spent building, waiting for the GE, and presenting a frame. Counters record draws, triangles, vertices and texture binds when the application increments them. Captures use the WPRF format and can be viewed in Perfetto.

## Build

Run `make profiler` with PSPDEV on PATH. Add `profiler/` to the compiler's include paths and link `libsprof.a` followed by PSPSDK's GU library. Compile the integration as C++17.

```make
SANDSTONE_TOOLS ?= third_party/SandstonePSPTools
INCDIR += $(SANDSTONE_TOOLS)/profiler
LIBDIR += $(SANDSTONE_TOOLS)/profiler
LIBS += -lsprof -lpspgu
```

For CMake, build the archive first and link it before `pspgu`.

```cmake
target_include_directories(my_app PRIVATE "${SANDSTONE_ROOT}/profiler")
target_link_libraries(my_app PRIVATE "${SANDSTONE_ROOT}/profiler/libsprof.a" pspgu)
target_compile_features(my_app PRIVATE cxx_std_17)
```

## Instrument a frame

Keep profiler calls on the application thread. Register static labels once, then pair the frame hooks with the renderer's existing calls.

```cpp
#include "sprof.hpp"
namespace prof = sandstone::prof;

// After sceGuInit, with an existing writable parent folder.
prof::init({"ms0:/PSP/GAME/MYAPP/profiles", buildId, true});
const auto update = prof::registerZone("update");
const auto scene = prof::registerPass("scene");

// In the frame loop.
prof::beginFrame();
{
    const prof::Scope zone(update);
    updateGame();
}
sceGuStart(GU_DIRECT, list);
prof::geMark(scene);
drawScene();
prof::count(prof::Draws, drawCount);
prof::listBuilt();
sceGuFinish();
sceGuSync(GU_SYNC_FINISH, GU_SYNC_WAIT);
prof::geDone();
presentFrame();
prof::endFrame();

// After the final list has completed, before sceGuTerm.
prof::shutdown();
```

Use `ge = false` for CPU-only profiling. In GE mode, reserve GU signal IDs `0x7000` through `0x701F` for profiler markers. The profiler forwards other signals and FINISH to callbacks it found at startup and restores those callbacks on shutdown. Keep one synchronized display list per measured frame and install callbacks before profiler initialization.

`summary()` publishes averages over 60 frames. GE pass times measure the interval between GE callbacks, which can include waits while the CPU is constructing a list. Use the measured GE wait after list construction and tests on physical hardware to interpret the result. `presentMs` includes everything after GE sync up to `endFrame()`, such as waiting for vblank, drawing a debug overlay, or swapping buffers.

## Capture and inspect

Call `requestCapture(120)` between frames and call `saveCapture()` when `captureReady()` becomes true. The buffer is allocated on request and the file is written outside the measured frame. Long captures are limited to complete frames that fit in the event buffer.

```sh
python3 tools/prof2chrome.py prof000.bin -o trace.json
```

Open the JSON in [Perfetto](https://ui.perfetto.dev/). Compare CPU scopes, GE markers and frame phases. Use PPSSPP to check that the integration and file export run. Use a real PSP to compare timings.

Build the example with `make profiler-demo`. Copy `dist/SANDSTONEPROFILER` to `PSP/GAME/`. Press **Cross** to record 120 frames, **Square** to toggle the CPU workload and **Start** to exit. The trace goes into `profiles/` beside the EBOOT and the demo writes `PROFILER.LOG`.

## GE load

`summary().geBusyMs` is the time between GE callbacks, so it includes stalls while the CPU builds the list. On hardware a SIGNAL interrupt fires when the GE's command front end *fetches* the signal, up to ~1.3 ms before the preceding primitives finish rasterizing (GESAMPV X1, PSP-3008). FINISH fires at completion. `gePassMs` therefore moves fill-heavy work into the following pass. The total from the first signal to FINISH is reliable. For the share of time the GE actually spends working, link the optional [gesamp](gesamp.md) module. sprof then drives its frame hooks and forwards FINISH and SIGNAL to it automatically.
