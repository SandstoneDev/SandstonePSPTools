/*
 * pspmem demo: the smallest program that uses every kind of memory pspmem hands out.
 *
 *   - pspmem_init: heap, the 4 MB volatile block, the 16 KB scratchpad, VRAM above the frame buffers;
 *   - one allocation of each kind;
 *   - pspmem_poll() once per frame, and a rebuild of the volatile cache whenever it was lost;
 *   - CROSS opens a system message dialog wrapped in pspmem_dialog_begin / pspmem_dialog_end;
 *   - START (or HOME) frees everything, calls pspmem_shutdown and exits.
 *
 * Try a sleep: slide POWER up briefly, wake the PSP again. The screen then shows that the
 * volatile cache was lost and rebuilt, while the scratchpad and VRAM blocks kept their contents.
 * Guide: docs/pspmem.md. Only results from a real PSP count; PPSSPP does not sleep.
 */
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspdebug.h>
#include <pspctrl.h>
#include <pspgu.h>
#include <psputility.h>
#include <stdio.h>
#include <string.h>
#include "pspmem.h"
#include "build.h"

PSP_MODULE_INFO("PSPMEMDEMO", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
/* Any negative PSP_HEAP_SIZE_KB means "largest free block minus the threshold" in today's pspsdk.
 * The threshold, not the negative number, sets the reserve: here 4 MB for stacks and file buffers. */
PSP_HEAP_SIZE_KB(-4096);
PSP_HEAP_THRESHOLD_SIZE_KB(4096);

/* 480x272 at stride 512: two 32-bit colour buffers and a 16-bit depth buffer = 0x154000 bytes.
 * pspmem's VRAM arena starts right after them. */
#define BUF_W     512
#define SCR_W     480
#define SCR_H     272
#define FB_BYTES  (BUF_W * SCR_H * 4)
#define Z_BYTES   (BUF_W * SCR_H * 2)
#define VRAM_MINE (2 * FB_BYTES + Z_BYTES)

#define CACHE_BYTES   (1024 * 1024)   /* volatile: a cache we can always rebuild */
#define TABLE_BYTES   (4 * 1024)      /* scratchpad: a small hot table */
#define STAGING_BYTES (64 * 1024)     /* VRAM: e.g. a texture */
#define WORK_BYTES    (256 * 1024)    /* heap: ordinary data */
#define UNCACHED(p)   ((volatile uint32_t *)((uintptr_t)(p) | 0x40000000u))

static unsigned int __attribute__((aligned(16))) g_list[4096];
static void *g_draw;                 /* the GU draw buffer (offset into VRAM) */
static volatile int g_quit;

static uint32_t *g_cache, *g_table, *g_staging, *g_work;
static uint32_t g_cache_gen;         /* the volatile generation the cache was built in */
static uint32_t g_rebuilds, g_last_lost_words;
static uint32_t g_ev_lost, g_ev_regained, g_ev_suspend, g_ev_resumed;
static char g_after_sleep[96] = "no sleep yet";
static char g_dialog_result[96] = "none yet";

static const char *const g_state_name[] = {
	"held", "given back for sleep", "given back for a dialog", "released by the program",
	"wanted, TryLock retrying", "unavailable"
};

/* ------------------------------------------------------------------ HOME */
static int exit_cb(int a, int b, void *c)
{
	(void)a; (void)b; (void)c;
	g_quit = 1;
	return 0;
}

static int cb_thread(SceSize args, void *argp)
{
	(void)args; (void)argp;
	sceKernelRegisterExitCallback(sceKernelCreateCallback("exit_cb", exit_cb, NULL));
	sceKernelSleepThreadCB();
	return 0;
}

/* ------------------------------------------------------------------ patterns */
static void fill(volatile uint32_t *p, uint32_t bytes, uint32_t seed)
{
	for (uint32_t i = 0; i < bytes / 4; i++) p[i] = seed ^ (i * 0x9E3779B1u);
}

static uint32_t differ(const volatile uint32_t *p, uint32_t bytes, uint32_t seed)
{
	uint32_t bad = 0;
	for (uint32_t i = 0; i < bytes / 4; i++) bad += p[i] != (seed ^ (i * 0x9E3779B1u));
	return bad;
}

/* The volatile block is a cache: rebuild it whenever its generation changed. */
static void rebuild_cache_if_lost(void)
{
	if (!g_cache || pspmem_volatile_enter() != 0) return;   /* not held right now: use a fallback */
	if (g_cache_gen != pspmem_volatile_generation()) {
		if (g_cache_gen) g_last_lost_words = differ(UNCACHED(g_cache), 4096, 0xCAC4E000u);
		fill(UNCACHED(g_cache), CACHE_BYTES, 0xCAC4E000u);
		g_cache_gen = pspmem_volatile_generation();
		g_rebuilds++;
	}
	pspmem_volatile_leave();
}

static void on_mem(uint32_t ev, void *arg)
{
	(void)arg;
	if (ev & PSPMEM_EV_LOST) g_ev_lost++;
	if (ev & PSPMEM_EV_REGAINED) g_ev_regained++;
	if (ev & PSPMEM_EV_SUSPEND_REQ) g_ev_suspend++;
	if (ev & PSPMEM_EV_RESUMED) g_ev_resumed++;
	if ((ev & PSPMEM_EV_RESUMED) && g_table && g_staging) {
		snprintf(g_after_sleep, sizeof g_after_sleep, "scratchpad %s, VRAM %s",
		         differ(UNCACHED(g_table), TABLE_BYTES, 0x5C000000u) ? "CHANGED" : "kept",
		         differ(UNCACHED(g_staging), STAGING_BYTES, 0x0E000000u) ? "CHANGED" : "kept");
	}
}

/* ------------------------------------------------------------------ screen */
static void gu_init(void)
{
	sceGuInit();
	sceGuStart(GU_DIRECT, g_list);
	sceGuDrawBuffer(GU_PSM_8888, (void *)0, BUF_W);
	sceGuDispBuffer(SCR_W, SCR_H, (void *)FB_BYTES, BUF_W);
	sceGuDepthBuffer((void *)(2 * FB_BYTES), BUF_W);
	sceGuOffset(2048 - SCR_W / 2, 2048 - SCR_H / 2);
	sceGuViewport(2048, 2048, SCR_W, SCR_H);
	sceGuScissor(0, 0, SCR_W, SCR_H);
	sceGuEnable(GU_SCISSOR_TEST);
	sceGuFinish();
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	sceDisplayWaitVblankStart();
	sceGuDisplay(GU_TRUE);
	g_draw = (void *)0;
	pspDebugScreenInitEx((void *)0x44000000, PSP_DISPLAY_PIXEL_FORMAT_8888, 0);
	pspDebugScreenEnableBackColor(0);
}

/* Clear the draw buffer with the GE, then print into it with the CPU. */
static void frame_begin(void)
{
	sceGuStart(GU_DIRECT, g_list);
	sceGuClearColor(0xFF302018);
	sceGuClearDepth(0);
	sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
	sceGuFinish();
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	pspDebugScreenSetBase((u32 *)(0x44000000u + (uintptr_t)g_draw));
	pspDebugScreenSetXY(0, 0);
}

static void frame_end(void)
{
	sceDisplayWaitVblankStart();
	g_draw = sceGuSwapBuffers();
}

static void print_status(void)
{
	static char report[512];
	pspmem_stats st;
	pspmem_get_stats(&st);
	pspDebugScreenPrintf("pspmem demo b%d   CROSS = message dialog   START = exit\n\n", BUILD_NUM);
	pspmem_report(report, sizeof report);
	pspDebugScreenPrintf("%s\n", report);
	pspDebugScreenPrintf("volatile: %s, generation %u\n", g_state_name[pspmem_volatile_state()],
	                     (unsigned)pspmem_volatile_generation());
	pspDebugScreenPrintf("cache: %s, rebuilt %u times; last loss %u of 1024 words\n",
	                     g_cache_gen == pspmem_volatile_generation() ? "valid" : "LOST, rebuild pending",
	                     (unsigned)g_rebuilds, (unsigned)g_last_lost_words);
	pspDebugScreenPrintf("events: lost %u, regained %u, sleep request %u, resumed %u\n", (unsigned)g_ev_lost,
	                     (unsigned)g_ev_regained, (unsigned)g_ev_suspend, (unsigned)g_ev_resumed);
	pspDebugScreenPrintf("power callbacks %u: suspends %u, resumes %u, relocks %u, failed TryLocks %u\n",
	                     (unsigned)st.callbacks, (unsigned)st.suspends, (unsigned)st.resumes, (unsigned)st.relocks,
	                     (unsigned)st.relock_failures);
	pspDebugScreenPrintf("after the last sleep: %s\n", g_after_sleep);
	pspDebugScreenPrintf("last dialog: %s\n\n", g_dialog_result);
	pspDebugScreenPrintf("Sleep test: slide POWER up briefly, then wake the PSP.\n");
}

/* ------------------------------------------------------------------ a system dialog */
static void run_dialog(void)
{
	static pspUtilityMsgDialogParams prm;   /* must stay valid while the dialog runs */
	memset(&prm, 0, sizeof prm);
	prm.base.size = sizeof prm;
	sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &prm.base.language);
	sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_BUTTON_SWAP, &prm.base.buttonSwap);
	prm.base.graphicsThread = 0x11;
	prm.base.accessThread = 0x13;
	prm.base.fontThread = 0x12;
	prm.base.soundThread = 0x10;
	prm.mode = PSP_UTILITY_MSGDIALOG_MODE_TEXT;
	prm.options = PSP_UTILITY_MSGDIALOG_OPTION_TEXT;
	strcpy(prm.message, "pspmem gave the volatile block back for this dialog.\n"
	                    "It takes it back when the dialog has closed.");

	pspmem_dialog_begin();                  /* BEFORE InitStart: the dialog needs the volatile block */
	uint32_t t0 = sceKernelGetSystemTimeLow();
	int visible_ms = -1;
	int rc = sceUtilityMsgDialogInitStart(&prm);
	for (int st = rc < 0 ? PSP_UTILITY_DIALOG_NONE : PSP_UTILITY_DIALOG_INIT; st != PSP_UTILITY_DIALOG_NONE;) {
		pspmem_poll();                      /* every frame, dialogs included */
		frame_begin();
		pspDebugScreenPrintf("pspmem demo b%d: message dialog (volatile %s)\n", BUILD_NUM,
		                     g_state_name[pspmem_volatile_state()]);
		st = sceUtilityMsgDialogGetStatus();
		if (st == PSP_UTILITY_DIALOG_VISIBLE) {
			if (visible_ms < 0) visible_ms = (int)((sceKernelGetSystemTimeLow() - t0) / 1000u);
			sceUtilityMsgDialogUpdate(1);
		} else if (st == PSP_UTILITY_DIALOG_QUIT) {
			sceUtilityMsgDialogShutdownStart();
		}
		frame_end();
	}
	int end_rc = pspmem_dialog_end();       /* after NONE: TryLock now, pspmem_poll() retries if needed */
	snprintf(g_dialog_result, sizeof g_dialog_result, "InitStart rc 0x%08X, visible after %d ms, TryLock rc 0x%08X",
	         (unsigned)rc, visible_ms, (unsigned)end_rc);
}

/* ------------------------------------------------------------------ main */
int main(void)
{
	SceUID th = sceKernelCreateThread("exit_thread", cb_thread, 0x11, 0x1000, 0, NULL);
	if (th >= 0) sceKernelStartThread(th, 0, NULL);
	gu_init();
	sceCtrlSetSamplingCycle(0);
	sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);

	pspmem_config cfg;
	memset(&cfg, 0, sizeof cfg);
	cfg.flags = PSPMEM_USE_SCRATCH;
	cfg.vram_reserved = VRAM_MINE;
	cfg.notify = on_mem;
	pspmem_init(&cfg);

	g_work = pspmem_alloc(PSPMEM_HEAP, WORK_BYTES, 64);
	g_cache = pspmem_alloc(PSPMEM_VOLATILE, CACHE_BYTES, 64);
	g_table = pspmem_alloc(PSPMEM_SCRATCH, TABLE_BYTES, 64);
	g_staging = pspmem_alloc(PSPMEM_VRAM, STAGING_BYTES, 64);
	if (g_work) fill(g_work, WORK_BYTES, 0x4EA90000u);
	if (g_table) fill(UNCACHED(g_table), TABLE_BYTES, 0x5C000000u);
	if (g_staging) fill(UNCACHED(g_staging), STAGING_BYTES, 0x0E000000u);
	rebuild_cache_if_lost();

	uint32_t prev = 0;
	while (!g_quit) {
		pspmem_poll();                      /* once per frame: sleep and dialog bookkeeping */
		rebuild_cache_if_lost();
		frame_begin();
		print_status();
		frame_end();

		SceCtrlData pad;
		sceCtrlPeekBufferPositive(&pad, 1);
		uint32_t pressed = pad.Buttons & ~prev;
		prev = pad.Buttons;
		if (pressed & PSP_CTRL_START) break;
		if (pressed & PSP_CTRL_CROSS) run_dialog();
	}

	pspmem_free(g_staging);
	pspmem_free(g_table);
	pspmem_free(g_cache);
	pspmem_free(g_work);
	pspmem_shutdown();
	sceGuTerm();
	sceKernelExitGame();
	return 0;
}
