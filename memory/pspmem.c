/* SPDX-License-Identifier: MIT  (Copyright (c) 2026 SandstoneDev; also published under MIT in PSPBench) */
/*
 * pspmem.c - see pspmem.h and docs/pspmem.md. Part of SandstonePSPTools (see LICENSE and NOTICE);
 * first written by the same author for MEMMAP in PSPBench (MIT).
 *
 * Design:
 *   - VOLATILE, SCRATCH and VRAM are arenas: a fixed table of blocks {offset, size, used}, kept in
 *     address order, covering the whole arena; first fit, free blocks merge with free neighbours.
 *     The table lives in our own RAM, never inside the arena, so a lost volatile block (suspend)
 *     loses only data, never the bookkeeping.
 *   - HEAP is newlib memalign / free.
 *   - Semaphores: `g_state` protects the tables (alloc / free / report); `g_guard` is the volatile
 *     critical section and protects the volatile state; `g_trace` protects the trace ring. Whoever
 *     gives the block back (pspmem_poll, the power callback, a dialog) takes `g_guard` first, so it
 *     waits until the program has left pspmem_volatile_enter() / leave().
 *   - The power callback runs in our own thread "pspmem_cb", which sleeps in sceKernelSleepThreadCB.
 *
 * The sleep sequence (uOFW src/kd/power/powerSwitch.c, _scePowerOffThread and
 * _scePowerSuspendOperation, firmware 6.60 reconstructed):
 *   1. POWER switch pressed: the callback argument gets PSP_POWER_CB_POWER_SWITCH (0x80000000)
 *      while it is held. Released within 2 s = suspend, held 2 s = standby. Then the power thread
 *      sets the hardware request: scePowerIsRequest() returns 1 from here until the whole
 *      suspend + resume is over (the request is cleared after the resume). With the callback mode
 *      on, the callback also gets a one-off 0x20000000 (suspend) / 0x10000000 (standby) request bit.
 *   2. It waits while any scePowerLock is held (no callback yet).
 *   3. It asks every system component ("query" sysevent); one that says no cancels the request
 *      without any callback.
 *   4. Callbacks with PSP_POWER_CB_SUSPENDING (or STANDBY).
 *   5. It waits, retrying every 10 ms, until no "Volatile Memory Lock" is held and no SUSPENDING
 *      callback is still running; then it locks the volatile block itself, saves the GE eDRAM into
 *      it and suspends. After the resume: RESUMING, then a one-off RESUME_COMPLETE.
 * scePowerIsSuspendRequired() is NOT about the switch: it says that the battery is so low that
 * the system will force a suspend (uOFW include/power_user.h). pspmem_poll() watches both.
 *
 * MEMMAP b1 on a PSP-3008 (6.61 ARK): with the block held, sliding POWER did nothing and the library's
 * callback never saw SUSPENDING. Since MEMMAP b2 the library gives the block back as soon as anything
 * in the list above shows (switch bit, request bits, IsRequest, IsSuspendRequired, SUSPENDING) and
 * traces each step. MEMMAP b2 and b4 on the same PSP: the callback got the switch bit first and gave
 * the block back (Unlock rc 0); SUSPENDING came 150-200 ms later; scePowerIsRequest() turned 1 only
 * together with SUSPENDING; the TryLock ~250 ms after RESUME_COMPLETE returned 0.
 */
#include <pspkernel.h>
#include <pspsuspend.h>
#include <psppower.h>
#include <pspge.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include "pspmem.h"

/* in libpsppower (scePower, user exports 0x7FA406DD / 0x78A1A796) but not in psppower.h */
int scePowerIsRequest(void);

#define MAX_BLOCKS   64
#define MIN_ALIGN    16u
#define VRAM_BASE    0x04000000u
#define SCRATCH_BASE 0x00010000u
#define SCRATCH_LEN  0x4000u
#define CACHED_ADDR(p) ((uint32_t)(uintptr_t)(p) & ~0x40000000u)   /* the uncached alias -> the cached one */

/* callback argument bits that pspsdk's psppower.h does not name (uOFW include/power_kernel.h) */
#define CB_POWERSW_STANDBY_REQUESTED 0x10000000u
#define CB_POWERSW_SUSPEND_REQUESTED 0x20000000u
/* everything that means "a sleep or standby is coming": give the block back */
#define CB_SLEEP_SIGNS (PSP_POWER_CB_POWER_SWITCH | CB_POWERSW_STANDBY_REQUESTED | CB_POWERSW_SUSPEND_REQUESTED | \
                        PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)

#define RELOCK_SETTLE_US 250000u   /* after a sleep request ended: wait this long before TryLock */
#define RELOCK_RETRY_US  100000u   /* between two failed TryLock attempts */
#define TRACE_N          64

typedef struct {
	uint32_t off, size;
	uint8_t used;
} Block;

typedef struct {
	uint32_t base, size;     /* size 0 = not available */
	int n;
	Block b[MAX_BLOCKS];
} Arena;

static Arena g_ar[PSPMEM_KINDS];          /* HEAP entry unused */
static int g_inited;
static SceUID g_state = -1, g_guard = -1, g_trace = -1, g_cb_thread = -1;
static int g_cb_slot = -1;
static uint32_t g_flags;
static pspmem_notify_fn g_notify;
static void *g_notify_arg;

/* volatile state: written under g_guard (g_sw_held and g_ev by the callback without it) */
static volatile int g_vol_held;           /* we hold the lock right now */
static volatile int g_vol_wanted;         /* the program wants it (not released by release() / a dialog) */
static volatile int g_dialog_depth;       /* pspmem_dialog_begin() without its end() */
static volatile int g_why;                /* PSPMEM_WHY_* of the current release, NONE while held */
static volatile uint32_t g_vol_gen;
static volatile int g_sw_held;            /* the power callback says the POWER switch is held now */
static volatile uint32_t g_ev;            /* events not reported by pspmem_poll yet */
static volatile int g_retry;              /* the last TryLock failed */
static uint32_t g_released_us, g_last_try_us, g_req_off_us;
static volatile uint32_t g_sw_off_us;     /* when the callback last saw the POWER switch let go */
static int g_req_bits;                    /* last IsRequest | IsSuspendRequired << 1 seen by the poll */
static uint32_t g_vol_addr, g_vol_size;
static volatile pspmem_stats g_st;

/* trace ring: written by the poll and the callback thread, read by one reader */
static pspmem_trace g_tr[TRACE_N];
static uint32_t g_tr_w, g_tr_r;

static void trace(int what, int reason, int32_t value)
{
	if (g_trace < 0) return;
	sceKernelWaitSema(g_trace, 1, NULL);
	pspmem_trace *t = &g_tr[g_tr_w % TRACE_N];
	t->t_us = sceKernelGetSystemTimeLow();
	t->what = (uint16_t)what;
	t->reason = (uint16_t)reason;
	t->value = value;
	g_tr_w++;
	if (g_tr_w - g_tr_r > TRACE_N) g_tr_r = g_tr_w - TRACE_N;   /* full: the oldest entries go */
	sceKernelSignalSema(g_trace, 1);
}

/* ------------------------------------------------------------------ arena */
static void arena_init(Arena *a, uint32_t base, uint32_t size)
{
	memset(a, 0, sizeof *a);
	a->base = base;
	a->size = size;
	if (size) {
		a->n = 1;
		a->b[0].off = 0;
		a->b[0].size = size;
		a->b[0].used = 0;
	}
}

static void arena_insert(Arena *a, int at, uint32_t off, uint32_t size, int used)
{
	memmove(&a->b[at + 1], &a->b[at], (size_t)(a->n - at) * sizeof(Block));
	a->b[at].off = off;
	a->b[at].size = size;
	a->b[at].used = (uint8_t)used;
	a->n++;
}

static void *arena_alloc(Arena *a, uint32_t size, uint32_t align)
{
	if (!a->size || !size) return NULL;
	size = (size + MIN_ALIGN - 1) & ~(MIN_ALIGN - 1);
	for (int i = 0; i < a->n; i++) {
		Block *b = &a->b[i];
		if (b->used || b->size < size) continue;
		uint32_t start = ((a->base + b->off + align - 1) & ~(align - 1)) - a->base;
		uint32_t pad = start - b->off;
		if ((uint64_t)pad + size > b->size) continue;
		uint32_t rest = b->size - pad - size;
		if (a->n + (pad ? 1 : 0) + (rest ? 1 : 0) > MAX_BLOCKS) return NULL;   /* table full */
		uint32_t boff = b->off;
		if (pad) {                         /* the gap before the aligned start stays free */
			b->size = pad;
			i++;
			arena_insert(a, i, boff + pad, size, 1);
		} else {
			b->size = size;
			b->used = 1;
		}
		if (rest) arena_insert(a, i + 1, start + size, rest, 0);
		return (void *)(uintptr_t)(a->base + start);
	}
	return NULL;
}

static int arena_free(Arena *a, uint32_t addr)
{
	if (!a->size || addr < a->base || addr >= a->base + a->size) return -1;
	uint32_t off = addr - a->base;
	for (int i = 0; i < a->n; i++) {
		if (a->b[i].off != off || !a->b[i].used) continue;
		a->b[i].used = 0;
		if (i + 1 < a->n && !a->b[i + 1].used) {          /* merge with the next */
			a->b[i].size += a->b[i + 1].size;
			memmove(&a->b[i + 1], &a->b[i + 2], (size_t)(a->n - i - 2) * sizeof(Block));
			a->n--;
		}
		if (i > 0 && !a->b[i - 1].used) {                 /* merge with the previous */
			a->b[i - 1].size += a->b[i].size;
			memmove(&a->b[i], &a->b[i + 1], (size_t)(a->n - i - 1) * sizeof(Block));
			a->n--;
		}
		return 0;
	}
	return -1;                                            /* not a block start: ignored */
}

static void arena_count(const Arena *a, uint32_t *freeb, uint32_t *largest, int *used_blocks)
{
	uint32_t f = 0, l = 0;
	int u = 0;
	for (int i = 0; i < a->n; i++) {
		if (a->b[i].used) { u++; continue; }
		f += a->b[i].size;
		if (a->b[i].size > l) l = a->b[i].size;
	}
	if (freeb) *freeb = f;
	if (largest) *largest = l;
	if (used_blocks) *used_blocks = u;
}

/* ------------------------------------------------------------------ volatile: lock and unlock */
/* Both run with g_guard held. */
static int vol_try_lock(int why_ended)
{
	void *p = NULL;
	int size = 0;
	static int last_rc = 1;
	int rc = sceKernelVolatileMemTryLock(0, &p, &size);
	g_last_try_us = sceKernelGetSystemTimeLow();
	if (rc == 0 || rc != last_rc) trace(PSPMEM_TR_RELOCK, why_ended, rc);   /* retries: only the first failure */
	last_rc = rc;
	if (rc == 0) {
		g_vol_addr = (uint32_t)(uintptr_t)p;
		g_vol_size = (uint32_t)size;
		g_vol_held = 1;
		g_retry = 0;
		g_why = PSPMEM_WHY_NONE;
	} else {
		g_retry = 1;
	}
	return rc;
}

static int vol_release(int why)
{
	int rc = 0;
	if (g_vol_held) {
		rc = sceKernelVolatileMemUnlock(0);
		g_vol_held = 0;
		g_vol_gen++;
		g_ev |= PSPMEM_EV_LOST;
		g_released_us = sceKernelGetSystemTimeLow();
		if (why == PSPMEM_WHY_POLL || why == PSPMEM_WHY_CALLBACK) g_st.suspends++;
		trace(PSPMEM_TR_RELEASE, why, rc);
	}
	if (g_why == PSPMEM_WHY_NONE || why == PSPMEM_WHY_DIALOG || why == PSPMEM_WHY_APP) g_why = why;
	return rc;
}

/* ------------------------------------------------------------------ the power callback */
static int power_cb(int count, int flags, void *arg)
{
	(void)count; (void)arg;
	uint32_t f = (uint32_t)flags;
	g_st.callbacks++;
	g_st.last_power_flags = f;
	trace(PSPMEM_TR_CALLBACK, PSPMEM_WHY_NONE, (int32_t)f);
	int sw = (f & PSP_POWER_CB_POWER_SWITCH) != 0;
	if (g_sw_held && !sw) g_sw_off_us = sceKernelGetSystemTimeLow();
	g_sw_held = sw;
	if (f & CB_SLEEP_SIGNS) {
		/* second line of defence: pspmem_poll() normally got here first */
		sceKernelWaitSema(g_guard, 1, NULL);              /* the program has left its volatile section */
		vol_release(PSPMEM_WHY_CALLBACK);
		sceKernelSignalSema(g_guard, 1);
	}
	if (f & PSP_POWER_CB_RESUME_COMPLETE) {
		g_st.resumes++;
		sceKernelWaitSema(g_guard, 1, NULL);
		g_ev |= PSPMEM_EV_RESUMED;                        /* pspmem_poll() takes the block back */
		sceKernelSignalSema(g_guard, 1);
	}
	return 0;
}

static int cb_thread(SceSize args, void *argp)
{
	(void)args; (void)argp;
	SceUID cb = sceKernelCreateCallback("pspmem_power", power_cb, NULL);
	g_cb_slot = scePowerRegisterCallback(-1, cb);
	sceKernelSleepThreadCB();
	return 0;
}

/* ------------------------------------------------------------------ public */
int pspmem_init(const pspmem_config *cfg)
{
	if (g_inited) return -1;
	pspmem_config c;
	memset(&c, 0, sizeof c);
	if (cfg) c = *cfg;
	g_flags = c.flags;
	g_notify = c.notify;
	g_notify_arg = c.notify_arg;
	g_state = sceKernelCreateSema("pspmem_state", 0, 1, 1, NULL);
	g_guard = sceKernelCreateSema("pspmem_guard", 0, 1, 1, NULL);
	g_trace = sceKernelCreateSema("pspmem_trace", 0, 1, 1, NULL);
	g_tr_w = g_tr_r = 0;
	memset(g_ar, 0, sizeof g_ar);
	memset((void *)&g_st, 0, sizeof g_st);

	/* VRAM above the program's own part */
	uint32_t vsize = c.vram_size ? c.vram_size : (uint32_t)sceGeEdramGetSize();
	uint32_t vres = c.vram_reserved ? c.vram_reserved : 0xCC000u;   /* 3 x 480x272 16-bit (2 colour + depth) */
	if (vsize > vres) arena_init(&g_ar[PSPMEM_VRAM], VRAM_BASE + vres, vsize - vres);

	if (c.flags & PSPMEM_USE_SCRATCH) arena_init(&g_ar[PSPMEM_SCRATCH], SCRATCH_BASE, SCRATCH_LEN);

	g_vol_held = 0;
	g_vol_wanted = 0;
	g_dialog_depth = 0;
	g_why = PSPMEM_WHY_NONE;
	g_vol_gen = 1;
	g_ev = 0;
	g_retry = 0;
	g_req_bits = 0;
	if (!(c.flags & PSPMEM_NO_VOLATILE)) {
		/* TryLock only: the blocking Lock would wait forever if a dialog or another module holds it */
		g_vol_wanted = 1;
		if (vol_try_lock(PSPMEM_WHY_NONE) == 0) arena_init(&g_ar[PSPMEM_VOLATILE], g_vol_addr, g_vol_size);
	}
	if (!(c.flags & PSPMEM_NO_SUSPEND_CB)) {
		g_cb_thread = sceKernelCreateThread("pspmem_cb", cb_thread, 0x11, 0x1000, PSP_THREAD_ATTR_USER, NULL);
		if (g_cb_thread >= 0) sceKernelStartThread(g_cb_thread, 0, NULL);
	}
	g_inited = 1;
	return 0;
}

uint32_t pspmem_poll(void)
{
	if (!g_inited) return 0;
	uint32_t now = sceKernelGetSystemTimeLow();

	/* 1. is a sleep coming? (IsRequest: the POWER switch or a software request; IsSuspendRequired:
	 *    a forced low-battery suspend; the callback's switch bit: the switch is held right now) */
	int req = scePowerIsRequest() > 0 ? 1 : 0;
	if (scePowerIsSuspendRequired() > 0) req |= 2;
	if (req != g_req_bits) {
		trace(PSPMEM_TR_REQUEST, PSPMEM_WHY_NONE, req);
		if (!req) g_req_off_us = now;
		g_req_bits = req;
	}
	int sleep_coming = req || g_sw_held;

	sceKernelWaitSema(g_guard, 1, NULL);
	if (sleep_coming) {
		g_ev |= PSPMEM_EV_SUSPEND_REQ;
		vol_release(PSPMEM_WHY_POLL);                     /* nothing to do if not held */
	} else if (!g_vol_held && g_vol_wanted && g_dialog_depth == 0 && !(g_flags & PSPMEM_NO_VOLATILE)) {
		/* 2. take it back: only when no request is pending (= after the resume, or the request was
		 *    cancelled), a moment after it ended, and not more often than every 100 ms */
		int after_sleep = g_why == PSPMEM_WHY_POLL || g_why == PSPMEM_WHY_CALLBACK;
		int settled = !after_sleep || (now - g_released_us >= RELOCK_SETTLE_US && now - g_req_off_us >= RELOCK_SETTLE_US &&
		                               now - g_sw_off_us >= RELOCK_SETTLE_US);
		if (settled && (!g_retry || now - g_last_try_us >= RELOCK_RETRY_US)) {
			int first = !g_ar[PSPMEM_VOLATILE].size;
			if (vol_try_lock(g_why) == 0) {
				g_st.relocks++;
				g_ev |= PSPMEM_EV_REGAINED;
				if (first) {                              /* init could not get it: set the arena up now */
					sceKernelWaitSema(g_state, 1, NULL);
					arena_init(&g_ar[PSPMEM_VOLATILE], g_vol_addr, g_vol_size);
					sceKernelSignalSema(g_state, 1);
				}
			} else {
				g_st.relock_failures++;
			}
		}
	}
	uint32_t ev = g_ev;
	g_ev = 0;
	sceKernelSignalSema(g_guard, 1);
	if (sleep_coming) ev |= PSPMEM_EV_SUSPEND_REQ;
	if (ev && g_notify) g_notify(ev, g_notify_arg);
	return ev;
}

void *pspmem_alloc(pspmem_kind kind, uint32_t size, uint32_t align)
{
	if (!g_inited || (unsigned)kind >= PSPMEM_KINDS || size == 0) return NULL;
	if (align < MIN_ALIGN) align = MIN_ALIGN;
	if (align & (align - 1)) return NULL;
	if (kind == PSPMEM_HEAP) return memalign(align, size);
	sceKernelWaitSema(g_state, 1, NULL);
	void *p = arena_alloc(&g_ar[kind], size, align);
	sceKernelSignalSema(g_state, 1);
	return p;
}

int pspmem_kind_of(const void *p)
{
	uint32_t a = CACHED_ADDR(p);
	for (int k = 1; k < PSPMEM_KINDS; k++)
		if (g_ar[k].size && a >= g_ar[k].base && a < g_ar[k].base + g_ar[k].size) return k;
	return p ? PSPMEM_HEAP : -1;
}

void pspmem_free(void *p)
{
	if (!p) return;
	int k = pspmem_kind_of(p);
	if (k == PSPMEM_HEAP) { free(p); return; }
	sceKernelWaitSema(g_state, 1, NULL);
	arena_free(&g_ar[k], CACHED_ADDR(p));
	sceKernelSignalSema(g_state, 1);
}

uint32_t pspmem_free_bytes(pspmem_kind kind)
{
	if (!g_inited || (unsigned)kind >= PSPMEM_KINDS) return 0;
	if (kind == PSPMEM_HEAP) { struct mallinfo mi = mallinfo(); return (uint32_t)mi.fordblks; }
	uint32_t f = 0;
	sceKernelWaitSema(g_state, 1, NULL);
	arena_count(&g_ar[kind], &f, NULL, NULL);
	sceKernelSignalSema(g_state, 1);
	return f;
}

uint32_t pspmem_largest(pspmem_kind kind)
{
	if (!g_inited || (unsigned)kind >= PSPMEM_KINDS || kind == PSPMEM_HEAP) return 0;
	uint32_t l = 0;
	sceKernelWaitSema(g_state, 1, NULL);
	arena_count(&g_ar[kind], NULL, &l, NULL);
	sceKernelSignalSema(g_state, 1);
	return l;
}

int pspmem_volatile_enter(void)
{
	if (!g_inited) return -1;
	sceKernelWaitSema(g_guard, 1, NULL);
	if (!g_vol_held) {
		sceKernelSignalSema(g_guard, 1);
		return -1;
	}
	return 0;
}

void pspmem_volatile_leave(void) { sceKernelSignalSema(g_guard, 1); }
uint32_t pspmem_volatile_generation(void) { return g_vol_gen; }
int pspmem_volatile_held(void) { return g_vol_held; }

pspmem_vol_state pspmem_volatile_state(void)
{
	if (!g_inited || (g_flags & PSPMEM_NO_VOLATILE)) return PSPMEM_VOL_UNAVAILABLE;
	if (g_vol_held) return PSPMEM_VOL_HELD;
	if (g_dialog_depth > 0) return PSPMEM_VOL_LOST_DIALOG;
	if (!g_vol_wanted) return PSPMEM_VOL_RELEASED;
	if (g_why == PSPMEM_WHY_POLL || g_why == PSPMEM_WHY_CALLBACK) return PSPMEM_VOL_LOST_SUSPEND;
	return PSPMEM_VOL_RETRY;
}

int pspmem_dialog_begin(void)
{
	if (!g_inited) return -1;
	sceKernelWaitSema(g_guard, 1, NULL);
	g_dialog_depth++;
	trace(PSPMEM_TR_DIALOG_BEGIN, PSPMEM_WHY_DIALOG, g_dialog_depth);
	int rc = vol_release(PSPMEM_WHY_DIALOG);
	sceKernelSignalSema(g_guard, 1);
	return rc;
}

int pspmem_dialog_end(void)
{
	int rc = 0;
	if (!g_inited) return -1;
	sceKernelWaitSema(g_guard, 1, NULL);
	if (g_dialog_depth > 0) g_dialog_depth--;
	trace(PSPMEM_TR_DIALOG_END, PSPMEM_WHY_DIALOG, g_dialog_depth);
	if (g_dialog_depth == 0 && g_vol_wanted && !g_vol_held && !(g_flags & PSPMEM_NO_VOLATILE)) {
		rc = vol_try_lock(PSPMEM_WHY_DIALOG);
		if (rc == 0) { g_st.relocks++; g_ev |= PSPMEM_EV_REGAINED; }
		else g_st.relock_failures++;                   /* the dialog still holds it: pspmem_poll() retries */
	}
	sceKernelSignalSema(g_guard, 1);
	return rc;
}

int pspmem_volatile_release(void)
{
	if (!g_inited) return -1;
	sceKernelWaitSema(g_guard, 1, NULL);
	g_vol_wanted = 0;
	int rc = vol_release(PSPMEM_WHY_APP);
	sceKernelSignalSema(g_guard, 1);
	return rc;
}

int pspmem_volatile_reacquire(void)
{
	int rc = 0;
	if (!g_inited || (g_flags & PSPMEM_NO_VOLATILE)) return -1;
	sceKernelWaitSema(g_guard, 1, NULL);
	g_vol_wanted = 1;
	if (!g_vol_held) {
		int first = !g_ar[PSPMEM_VOLATILE].size;
		rc = vol_try_lock(g_why);
		if (rc == 0) {
			g_st.relocks++;
			g_ev |= PSPMEM_EV_REGAINED;
			if (first) {
				sceKernelWaitSema(g_state, 1, NULL);
				arena_init(&g_ar[PSPMEM_VOLATILE], g_vol_addr, g_vol_size);
				sceKernelSignalSema(g_state, 1);
			}
		} else {
			g_st.relock_failures++;
		}
	}
	sceKernelSignalSema(g_guard, 1);
	return rc;
}

void pspmem_get_stats(pspmem_stats *out)
{
	if (out) memcpy(out, (const void *)&g_st, sizeof *out);
}

int pspmem_trace_read(pspmem_trace *out, int max)
{
	int n = 0;
	if (!out || max <= 0 || g_trace < 0) return 0;
	sceKernelWaitSema(g_trace, 1, NULL);
	while (g_tr_r != g_tr_w && n < max) out[n++] = g_tr[g_tr_r++ % TRACE_N];
	sceKernelSignalSema(g_trace, 1);
	return n;
}

int pspmem_report(char *buf, int len)
{
	static const char *const name[PSPMEM_KINDS] = { "HEAP", "VOLATILE", "SCRATCH", "VRAM" };
	int o = 0;
	if (!buf || len <= 0) return 0;
	buf[0] = 0;
	if (!g_inited) return snprintf(buf, len, "pspmem: not initialised\n");
	struct mallinfo mi = mallinfo();
	o += snprintf(buf + o, len - o, "%-8s newlib arena %u KB, in use %u KB, free %u KB\n", name[0],
	              (unsigned)(mi.arena >> 10), (unsigned)(mi.uordblks >> 10), (unsigned)(mi.fordblks >> 10));
	sceKernelWaitSema(g_state, 1, NULL);
	for (int k = 1; k < PSPMEM_KINDS && o < len; k++) {
		const Arena *a = &g_ar[k];
		if (!a->size) {
			o += snprintf(buf + o, len - o, "%-8s not available\n", name[k]);
			continue;
		}
		uint32_t f, l;
		int u;
		arena_count(a, &f, &l, &u);
		o += snprintf(buf + o, len - o, "%-8s %u KB @%08X: %d used, free %u KB, max %u KB", name[k],
		              (unsigned)(a->size >> 10), (unsigned)a->base, u, (unsigned)(f >> 10), (unsigned)(l >> 10));
		if (k == PSPMEM_VOLATILE && o < len)
			o += snprintf(buf + o, len - o, ", %s g%u", g_vol_held ? "held" : "NOT held", (unsigned)g_vol_gen);
		if (o < len) o += snprintf(buf + o, len - o, "\n");
	}
	sceKernelSignalSema(g_state, 1);
	if (o >= len) o = len - 1;
	return o;
}

void pspmem_shutdown(void)
{
	if (!g_inited) return;
	if (g_cb_slot >= 0) scePowerUnregisterCallback(g_cb_slot);
	if (g_cb_thread >= 0) sceKernelTerminateDeleteThread(g_cb_thread);
	g_cb_slot = -1;
	g_cb_thread = -1;
	sceKernelWaitSema(g_guard, 1, NULL);
	g_vol_wanted = 0;
	vol_release(PSPMEM_WHY_SHUTDOWN);
	sceKernelSignalSema(g_guard, 1);
	sceKernelDeleteSema(g_state);
	sceKernelDeleteSema(g_guard);
	sceKernelDeleteSema(g_trace);
	g_state = g_guard = g_trace = -1;
	memset(g_ar, 0, sizeof g_ar);
	g_inited = 0;
}
