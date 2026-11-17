#include "sprof.hpp"

#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <pspkernel.h>
#include <pspthreadman.h>

#include <cstdio>
#include <cstring>

PSP_MODULE_INFO("SandstoneProfilerDemo", PSP_MODULE_USER, 0, 1);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER);
PSP_MAIN_THREAD_STACK_SIZE_KB(64);

namespace {
namespace prof = sandstone::prof;
constexpr unsigned kBuild = 1;
constexpr unsigned kCaptureFrames = 120;
constexpr int kStride = 512, kWidth = 480, kHeight = 272;
constexpr unsigned kSecondBuffer = kStride * kHeight * 2;
alignas(16) unsigned displayList[8192];
volatile int exitRequested = 0;
volatile unsigned workResult = 0;

struct Vertex {
    unsigned color;
    short x, y, z, padding;
};

int exitCallback(int, int, void*)
{
    exitRequested = 1;
    return 0;
}

int callbacks(SceSize, void*)
{
    const SceUID callback = sceKernelCreateCallback("demo_exit", exitCallback, nullptr);
    if (callback >= 0) sceKernelRegisterExitCallback(callback);
    sceKernelSleepThreadCB();
    return 0;
}

bool siblingPath(char* output, size_t capacity, const char* eboot, const char* name)
{
    const char* slash = std::strrchr(eboot, '/');
    const int prefix = slash ? static_cast<int>(slash - eboot) + 1 : 0;
    const int size = std::snprintf(output, capacity, "%.*s%s", prefix, eboot, name);
    return size >= 0 && static_cast<size_t>(size) < capacity;
}

void drawTriangle(unsigned frame)
{
    const short x = 125 + static_cast<short>(frame % 70u);
    auto* vertices = static_cast<Vertex*>(sceGuGetMemory(3 * sizeof(Vertex)));
    vertices[0] = {0xFF6060FFu, x, 124, 0, 0};
    vertices[1] = {0xFF60FF60u, static_cast<short>(x + 110), 224, 0, 0};
    vertices[2] = {0xFFFF6060u, static_cast<short>(x - 65), 224, 0, 0};
    sceGuDrawArray(GU_TRIANGLES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                   3, nullptr, vertices);
    prof::count(prof::Draws);
    prof::count(prof::Triangles);
    prof::count(prof::Vertices, 3);
}

} // namespace

int main(int argc, char** argv)
{
    char directory[160], logPath[160];
    const char* eboot = argc > 0 && argv[0] ? argv[0] : "EBOOT.PBP";
    const bool havePaths = siblingPath(directory, sizeof(directory), eboot, "profiles") &&
                           siblingPath(logPath, sizeof(logPath), eboot, "PROFILER.LOG");
    std::FILE* log = havePaths ? std::fopen(logPath, "a") : nullptr;
    const SceUID thread = sceKernelCreateThread("demo_callbacks", callbacks, 0x11, 0x1000,
                                                PSP_THREAD_ATTR_USER, nullptr);
    if (thread >= 0) sceKernelStartThread(thread, 0, nullptr);

    sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);
    sceGuInit();
    sceGuStart(GU_DIRECT, displayList);
    sceGuDrawBuffer(GU_PSM_5650, nullptr, kStride);
    sceGuDispBuffer(kWidth, kHeight, reinterpret_cast<void*>(kSecondBuffer), kStride);
    sceGuOffset(2048 - kWidth / 2, 2048 - kHeight / 2);
    sceGuViewport(2048, 2048, kWidth, kHeight);
    sceGuScissor(0, 0, kWidth, kHeight);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuShadeModel(GU_SMOOTH);
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WAIT);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    pspDebugScreenInitEx(nullptr, PSP_DISPLAY_PIXEL_FORMAT_565, 0);

    const bool ready = prof::init({havePaths ? directory : nullptr, kBuild, true});
    const auto update = prof::registerZone("demo.update");
    const auto draw = prof::registerZone("demo.draw");
    const auto clearPass = prof::registerPass("clear");
    const auto trianglePass = prof::registerPass("triangle");
    unsigned lastButtons = 0, frame = 0;
    bool heavy = false;
    void* drawOffset = nullptr;
    const char* captureMessage = "Ready";
    bool automaticSave = false;
    auto save = [&]() {
        automaticSave = false;
        if (!prof::saveCapture()) {
            captureMessage = "Save failed - Cross to retry";
            return;
        }
        captureMessage = "Saved capture";
        if (log) {
            std::fprintf(log, "profiler_capture_written %s\n", prof::lastCapturePath());
            std::fflush(log);
        }
    };
    if (log) {
        std::fprintf(log, "profiler_demo_start build=%u ready=%d\n", kBuild, ready);
        std::fflush(log);
    }

    while (!exitRequested) {
        SceCtrlData pad = {};
        sceCtrlPeekBufferPositive(&pad, 1);
        const unsigned pressed = pad.Buttons & ~lastButtons;
        lastButtons = pad.Buttons;
        if (pressed & PSP_CTRL_START) break;
        if (pressed & PSP_CTRL_SQUARE) heavy = !heavy;
        if (pressed & PSP_CTRL_CROSS) {
            if (prof::captureReady()) {
                save();
            } else if (prof::requestCapture(kCaptureFrames)) {
                automaticSave = true;
                captureMessage = "Recording 120 frames";
            } else if (!prof::capturing()) {
                captureMessage = "Capture unavailable";
            }
        }

        prof::beginFrame();
        {
            const prof::Scope zone(update);
            unsigned value = frame;
            const unsigned steps = heavy ? 70000u : 1000u;
            for (unsigned i = 0; i < steps; ++i)
                value = (value ^ (value >> 9)) * 1664525u + i;
            workResult = value;
        }

        sceGuStart(GU_DIRECT, displayList);
        {
            const prof::Scope zone(draw);
            prof::geMark(clearPass);
            sceGuClearColor(0xFF2A2018u);
            sceGuClear(GU_COLOR_BUFFER_BIT);
            prof::geMark(trianglePass);
            drawTriangle(frame++);
        }
        prof::listBuilt();
        sceGuFinish();
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WAIT);
        prof::geDone();

        pspDebugScreenSetOffset(static_cast<int>(reinterpret_cast<uintptr_t>(drawOffset)));
        pspDebugScreenSetXY(0, 0);
        const auto& stats = prof::summary();
        pspDebugScreenPrintf(" SandstoneProfiler Demo  build %u\n\n", kBuild);
        pspDebugScreenPrintf(" Frame %.2fms  CPU build %.2fms  GE wait %.2fms\n",
                             stats.frameMs, stats.buildMs, stats.geTailMs);
        pspDebugScreenPrintf(" GE signals %.2fms  Present %.2fms\n", stats.geBusyMs, stats.presentMs);
        pspDebugScreenPrintf(" Update %.2fms  Draws %.0f  Triangles %.0f\n",
                             stats.zoneSelfMs[update], stats.counters[prof::Draws],
                             stats.counters[prof::Triangles]);
        pspDebugScreenPrintf(" Cross: capture  Square: CPU load %s  Start: exit\n", heavy ? "HIGH" : "LOW");
        pspDebugScreenPrintf(" %s\n", captureMessage);

        sceDisplayWaitVblankStart();
        drawOffset = sceGuSwapBuffers();
        prof::endFrame();
        if (automaticSave && !prof::capturing()) {
            if (prof::captureReady()) save();
            else {
                automaticSave = false;
                captureMessage = "Capture exceeded its event budget";
            }
        }
    }

    prof::shutdown();
    sceGuTerm();
    if (log) {
        std::fputs("profiler_demo_exit\n", log);
        std::fclose(log);
    }
    sceKernelExitGame();
    return 0;
}
