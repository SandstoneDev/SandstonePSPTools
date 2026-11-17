#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspthreadman.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "build.h"
#include "sdbg.h"

PSP_MODULE_INFO("SandstoneDebugDemo", PSP_MODULE_USER, 0, 1);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER);
PSP_MAIN_THREAD_STACK_SIZE_KB(64);

static volatile int exit_requested;
static FILE *demo_log;

static void log_line(const char *format, ...)
{
    char line[256];
    va_list args;

    va_start(args, format);
    int length = vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    if (length < 0) return;
    if (length > (int)sizeof(line) - 2) length = (int)sizeof(line) - 2;
    line[length++] = '\n';
    sdbg_log_append(line, length);
    if (demo_log) {
        fwrite(line, 1, (size_t)length, demo_log);
        fflush(demo_log);
    }
}

static int sibling_path(char *out, size_t capacity, const char *eboot, const char *name)
{
    const char *slash = strrchr(eboot, '/');
    int base_length = slash ? (int)(slash - eboot) + 1 : 0;
    int length = snprintf(out, capacity, "%.*s%s", base_length, eboot, name);
    return length >= 0 && (size_t)length < capacity;
}

static int sync_log_device(const char *path)
{
    char device[16];
    const char *colon = strchr(path, ':');
    if (!colon || colon == path || (size_t)(colon - path) + 2 > sizeof(device))
        return -1;
    const size_t length = (size_t)(colon - path) + 1;
    memcpy(device, path, length);
    device[length] = '\0';
    return sceIoSync(device, 0);
}

static int write_exit_receipt(const char *path, int armed, int released)
{
    FILE *receipt = fopen(path, "w");
    if (!receipt) return 0;
    const int written = fprintf(receipt, "build=%d handlers_armed=%d handlers_released=%d\n",
                                BUILD_NUMBER, armed, released);
    const int closed = fclose(receipt);
    return written > 0 && closed == 0;
}

static int on_exit(int arg1, int arg2, void *context)
{
    (void)arg1;
    (void)arg2;
    (void)context;
    exit_requested = 1;
    return 0;
}

static int callback_thread(SceSize arguments, void *argument)
{
    (void)arguments;
    (void)argument;
    SceUID callback = sceKernelCreateCallback("demo_exit", on_exit, NULL);
    if (callback >= 0) sceKernelRegisterExitCallback(callback);
    sceKernelSleepThreadCB();
    return 0;
}

static void start_exit_callback(void)
{
    SceUID thread = sceKernelCreateThread("demo_callbacks", callback_thread, 0x11, 0x1000,
                                         PSP_THREAD_ATTR_USER, NULL);
    if (thread >= 0) sceKernelStartThread(thread, 0, NULL);
}

static int handlers_armed(const char *path)
{
    FILE *status = fopen(path, "r");
    if (!status) return 0;
    unsigned count = 0;
    unsigned watcher = 0;
    unsigned start_result = 1;
    char line[128];
    while (fgets(line, sizeof(line), status)) {
        if (sscanf(line, "ARMED %x", &count) == 1) continue;
        if (sscanf(line, "WATCH %x %x", &watcher, &start_result) == 2) break;
    }
    fclose(status);
    return count <= 16u && watcher > 0 && watcher < 0x80000000u && start_result == 0 ? (int)count : 0;
}

/* A controlled fault in this application, after a deliberate button chord. */
__attribute__((noinline)) void demo_test_fault(void)
{
    __asm__ volatile("break 7" ::: "memory");
}

int main(int argc, char **argv)
{
    char module_path[96], report_path[96], status_path[96], log_path[96], exit_path[96];
    const char *eboot = argc > 0 && argv[0] ? argv[0] : "EBOOT.PBP";
    const int have_paths =
        sibling_path(module_path, sizeof(module_path), eboot, "sdbg.prx") &&
        sibling_path(report_path, sizeof(report_path), eboot, "CRASH.TXT") &&
        sibling_path(status_path, sizeof(status_path), eboot, "ARMED.TXT") &&
        sibling_path(log_path, sizeof(log_path), eboot, "DEMO.LOG") &&
        sibling_path(exit_path, sizeof(exit_path), eboot, "EXIT.TXT");

    pspDebugScreenInit();
    sceDisplayWaitVblankStart();
    start_exit_callback();
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);

    int started = 0;
    int armed = 0;
    if (have_paths) {
        demo_log = fopen(log_path, "a");
        sdbg_cfg config = {
            .prx_path = module_path,
            .report_path = report_path,
            .build = BUILD_NUMBER,
            .enable = 1,
        };
        sdbg_set_log(log_line, log_line);
        FILE *fresh_status = fopen(status_path, "w");
        if (fresh_status) fclose(fresh_status);
        started = sdbg_init(&config);
        if (fresh_status && started) armed = handlers_armed(status_path);
        sdbg_watch_thread("demo_main", sceKernelGetThreadId());
    }
    log_line("demo_start build=%d module=%d armed=%d display=%d", BUILD_NUMBER, started, armed, sdbg_refresh_display());
    if (demo_log) sync_log_device(log_path);

    pspDebugScreenPrintf("SandstoneDebug Demo  build %d\n\n", BUILD_NUMBER);
    pspDebugScreenPrintf("Catcher  %s\n", armed ? "armed" : "unavailable");
    if (!have_paths) pspDebugScreenPrintf("Install in a shorter folder path.\n");
    pspDebugScreenPrintf("Triangle  record thread and stack status\n");
    pspDebugScreenPrintf("Square    show diagnostic markers\n");
    pspDebugScreenPrintf("Start     return to XMB\n");
    if (armed) pspDebugScreenPrintf("L + R + Cross   intentionally stop this demo\n");

    unsigned previous = 0;
    const unsigned fault_buttons = PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_CROSS;
    while (!exit_requested) {
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned pressed = pad.Buttons & ~previous;
        previous = pad.Buttons;

        if (pressed & PSP_CTRL_START) break;
        if (pressed & PSP_CTRL_TRIANGLE) {
            sdbg_stack_report("demo");
            sdbg_thread_report();
            pspDebugScreenPrintf("Thread status written to DEMO.LOG\n");
        }
        if (pressed & PSP_CTRL_SQUARE) {
            sdbg_mark(0, 4);
            sdbg_mark(1, 8);
            log_line("demo_markers rows=2");
        }
        if (armed && (pressed & PSP_CTRL_CROSS) && (pad.Buttons & fault_buttons) == fault_buttons) {
            log_line("demo_fault_requested");
            /* Keep a tagged frame on the demo thread's own stack. */
            demo_test_fault();
        }
        sceDisplayWaitVblankStart();
    }

    pspDebugScreenPrintf("\nReleasing handlers...\n");
    log_line("demo_exit_requested build=%d", BUILD_NUMBER);
    const int released = sdbg_shutdown();
    pspDebugScreenPrintf("Released %d of %d handlers\n", released, armed);
    log_line("demo_exit handlers_released=%d", released);
    if (demo_log) fclose(demo_log);
    const int wrote_receipt = have_paths && write_exit_receipt(exit_path, armed, released);
    const int sync_result = have_paths ? sync_log_device(exit_path) : -1;
    pspDebugScreenPrintf("EXIT.TXT %s\n", wrote_receipt && sync_result >= 0 ? "saved" : "write or sync failed");
    sceKernelDelayThread(2500000);
    sceKernelExitGame();
    return 0;
}
