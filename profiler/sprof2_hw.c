/*
 * sprof2_hw.c - hardware counters for sprof2 through the user-mode counter window (write-table item K3,
 * SandstonePSPTools docs/PROFILER_V2_KERNEL_WRITE_TABLE.md). Optional: link this file and -lpspkubridge (ARK).
 *
 * Kernel mode runs ONLY in the four k_* functions below, through ARK's kubridge kuKernelCall (as PSPBench PROFK1),
 * and only at attach, close, re-enable and the bench's H4: never once per frame.
 * Every hardware access of this file:
 *   K3-R0  read  0xBC000030 (the bus register: its original value)                    k_open, interrupts off
 *   K3-W1  write 0xBC000030 = original | 0x300, only if the original is 0             k_open, interrupts off
 *   K3-W2  write 0xBC000030 = original; then read it back for the log                  k_close, interrupts off
 *   K1-R0  read  0xBC400000 (the counter enable, original)                            k_open
 *   K1-W1  write 0xBC400000 = 1                                                      k_open; k_reenable after a
 *                                                                                    failed health check only
 *   K1-W2  write 0xBC400000 = the K1-R0 value                                        k_close; k_clear (bench H4)
 *   K3-U   user reads of 0x5C400000..0x5C40004C, only while the window is open         win_* below
 * Never: 0xBC400050 / 0x5C400050; writes to the counters or through the window; any other bit or word of
 * 0xBC000000..0xBC00007C. tools/hwcheck.py checks the disassembly of every build for exactly this.
 *
 * The window is closed (K3-W2, then K1-W2) at sprof_shutdown, by sprof_hw_close() (the port's exit callback /
 * HOME), before a suspend (own power callback), and on every error path. After a resume it is opened again only
 * if 0xBC000030 reads 0 (the owner's strict rule); otherwise the counters stay off, logged.
 *
 * Build 7 of PROFV2 removed the kernel-snapshot fallback (K1-R1 through kuKernelCall once per frame). On a PSP-1000
 * its bench run (H6) read nothing: the bench attached it without the fallback flag, so the counters were never
 * enabled and every snapshot returned before touching the hardware. One of its two runs still powered the console
 * off, with nothing but ~2,400 empty kuKernelCall round trips per run on the kernel side. Until that is understood
 * no path of this file calls the kernel per frame.
 * A thread that closes the window first stops new reads, then waits for a read in flight on another thread.
 */
#include <pspkernel.h>
#include <pspsdk.h>
#include <psppower.h>
#include <pspiofilemgr.h>
#include <kubridge.h>
#include <string.h>
#include <stdlib.h>
#include "sprof2.h"

#define NO_INSTR __attribute__((no_instrument_function))
#define KMODE    __attribute__((noinline, no_instrument_function))

#define BUSPROT_30 0xBC000030u
#define PERF_BASE  0xBC400000u
#define WIN_BASE   0x5C400000u
#define PERF_WORDS 20u
_Static_assert(PERF_BASE + PERF_WORDS * 4u == 0xBC400050u, "kernel reads stop before 0xBC400050");
_Static_assert(WIN_BASE + PERF_WORDS * 4u == 0x5C400050u, "window reads stop before 0x5C400050");
#define USER_LO 0x08800000u
#define USER_HI 0x0C000000u

#define MAX_FW   8u          /* words per frame */
#define MAX_ZW   4u          /* words per zone */
#define ZD       16u         /* zone depth, as sprof2.c */

/* ================================================================== kernel mode (kuKernelCall) */
static volatile uint32_t k_b30_orig, k_win_open, k_k1_orig, k_k1_on;

static KMODE int k_user_ok(uint32_t a, uint32_t bytes)
{
	return (a & 3u) == 0 && a >= USER_LO && a <= USER_HI - bytes;
}

/* a1 = out[2] (the bus register's value, the counter enable's original). Returns 0 opened, 1 not opened
 * (out[0] != 0: someone else owns the register), 2 already open, -1 bad pointer. */
static KMODE int k_open(uint32_t a1, uint32_t a2)
{
	(void)a2;
	if (!k_user_ok(a1, 8)) return -1;
	if (k_win_open) return 2;
	volatile uint32_t *r = (volatile uint32_t *)BUSPROT_30;
	int rc = 1;
	int s = pspSdkDisableInterrupts();
	uint32_t orig = *r;                          /* K3-R0 */
	if (orig == 0) {
		*r = orig | 0x300u;                      /* K3-W1 */
		k_b30_orig = orig;
		k_win_open = 1;
		rc = 0;
	}
	pspSdkEnableInterrupts(s);
	if (rc == 0) {
		volatile uint32_t *p = (volatile uint32_t *)PERF_BASE;
		if (!k_k1_on) {
			k_k1_orig = p[0];                    /* K1-R0 */
			p[0] = 1u;                           /* K1-W1 */
			k_k1_on = 1;
		}
	}
	((uint32_t *)a1)[0] = orig;
	((uint32_t *)a1)[1] = k_k1_orig;
	return rc;
}

/* window first, then the counters. Returns the bus register read back after K3-W2 (masked to 31 bits), or
 * 0x7FFFFFFF if the window was not open. */
static KMODE int k_close(uint32_t a1, uint32_t a2)
{
	(void)a1; (void)a2;
	uint32_t back = 0x7FFFFFFFu;
	if (k_win_open) {
		volatile uint32_t *r = (volatile uint32_t *)BUSPROT_30;
		int s = pspSdkDisableInterrupts();
		*r = k_b30_orig;                         /* K3-W2 */
		back = *r;
		k_win_open = 0;
		pspSdkEnableInterrupts(s);
	}
	if (k_k1_on) {
		volatile uint32_t *p = (volatile uint32_t *)PERF_BASE;
		p[0] = k_k1_orig;                        /* K1-W2 */
		k_k1_on = 0;
	}
	return (int)(back & 0x7FFFFFFFu);
}

/* after a failed health check only */
static KMODE int k_reenable(uint32_t a1, uint32_t a2)
{
	(void)a1; (void)a2;
	if (!k_k1_on) return -2;
	volatile uint32_t *p = (volatile uint32_t *)PERF_BASE;
	p[0] = 1u;                                   /* K1-W1 */
	return 0;
}

/* bench H4 only: the enable back to its original value (K1-W2) while the window stays open */
static KMODE int k_clear(uint32_t a1, uint32_t a2)
{
	(void)a1; (void)a2;
	if (!k_k1_on) return -2;
	volatile uint32_t *p = (volatile uint32_t *)PERF_BASE;
	p[0] = k_k1_orig;                            /* K1-W2 */
	return 0;
}

static NO_INSTR int kcall(int (*fn)(uint32_t, uint32_t), uint32_t a1, uint32_t a2)
{
	struct KernelCallArg a;
	memset(&a, 0, sizeof a);
	a.arg1 = a1;
	a.arg2 = a2;
	int r = kuKernelCall((void *)fn, &a);
	return r < 0 ? r : (int)a.ret1;
}

/* ================================================================== user mode */
/* K3-U: the only code that reads the window. Callers hold the read flag (win_enter / win_leave). */
static inline __attribute__((always_inline)) uint32_t win_word(uint32_t i)
{
	return ((volatile uint32_t *)WIN_BASE)[i];
}

typedef struct { uint32_t t, from, to, reason, value; } HwEv;
#define HWEV_N 64u
enum { R_OPEN = 1, R_REFUSED, R_WORD0, R_REENABLE, R_SUSPEND, R_RESUME_OPEN, R_RESUME_REFUSED, R_CLOSE,
       R_BRIDGE, R_EMULATOR, R_FORCED, R_CLEAR_TEST };

typedef struct { uint32_t flags; uint32_t d[MAX_FW]; } HwFrame;      /* flags: 1 invalid, 2 kernel, 4 no data */
typedef struct { uint32_t ev; uint32_t d[MAX_ZW]; } HwZone;

static struct {
	int attached;
	sprof_hw_config cfg;
	volatile int state;
	volatile int reading;
	volatile int zone_on;
	uint32_t fw[MAX_FW], nfw, zw[MAX_ZW], nzw;
	uint32_t open_out[2] __attribute__((aligned(16)));
	uint32_t b30_seen, k1_orig, close_back;
	uint32_t reenables, invalid_frames, kernel_errors;
	volatile int reenable_req;
	volatile uint32_t epoch;                     /* bumped by every close / re-open: snapshots across it are void */
	/* frames */
	HwFrame *fr;
	uint32_t fr_mask;
	uint32_t fb[MAX_FW], fb_w0, fb_epoch;
	int fb_ok;
	/* zones */
	HwZone *zr;
	uint32_t zr_mask, zr_n;
	uint32_t zb[ZD][MAX_ZW], zb_epoch[ZD];
	uint8_t zb_ok[ZD];
	/* events */
	HwEv ev[HWEV_N];
	volatile uint32_t ev_n;
	/* calibration, ns and x10 counts */
	uint32_t c_snap, c_zone, c_ksnap;
	int32_t fp_sample_x10[PERF_WORDS], fp_zone_x10[PERF_WORDS];
	uint32_t fp_samples;
	/* power callback */
	SceUID pwr_thread;
	int pwr_slot;
	volatile int closed_for_suspend;
	/* the last frame and zone, for the bench */
	HwFrame last_fr;
	uint32_t last_z[1 + MAX_ZW];
} H;

static NO_INSTR uint32_t now(void) { return sceKernelGetSystemTimeLow(); }

static NO_INSTR void log_ev(int from, int to, int reason, uint32_t value)
{
	uint32_t n = H.ev_n;
	if (n < HWEV_N) { HwEv *e = &H.ev[n]; e->t = now(); e->from = (uint32_t)from; e->to = (uint32_t)to; e->reason = (uint32_t)reason; e->value = value; }
	H.ev_n = n + 1;
}

static inline __attribute__((always_inline)) int win_enter(void)
{
	H.reading = 1;
	if (H.state != SPROF_HW_WINDOW) { H.reading = 0; return 0; }
	return 1;
}
static inline __attribute__((always_inline)) void win_leave(void) { H.reading = 0; }

/* close everything: new reads stop at once, a read in flight on another thread is waited for (50 ms at most) */
static NO_INSTR void close_all(int reason)
{
	int from = H.state;
	if (from == SPROF_HW_OFF && !k_win_open && !k_k1_on) return;
	H.state = SPROF_HW_OFF;
	H.epoch++;
	for (int i = 0; i < 500 && H.reading; i++) sceKernelDelayThread(100);
	int back = kcall(k_close, 0, 0);
	H.close_back = (uint32_t)back;
	log_ev(from, SPROF_HW_OFF, reason, (uint32_t)back);
}

/* open (attach or resume): returns the new state */
static NO_INSTR int open_window(int reason_ok, int reason_refused)
{
	int rc = kcall(k_open, (uint32_t)(uintptr_t)H.open_out, 0);
	if (rc < 0) { log_ev(H.state, SPROF_HW_OFF, R_BRIDGE, (uint32_t)rc); H.state = SPROF_HW_OFF; return H.state; }
	H.b30_seen = H.open_out[0];
	H.k1_orig = H.open_out[1];
	H.epoch++;
	if (rc == 0 || rc == 2) {
		/* the window is open: check that it shows the enabled counter block (an unknown model: counters off) */
		uint32_t w0 = win_word(0);
		if (w0 != 1u) {
			int back = kcall(k_close, 0, 0);
			log_ev(SPROF_HW_WINDOW, SPROF_HW_OFF, R_WORD0, w0);
			H.close_back = (uint32_t)back;
			H.state = SPROF_HW_OFF;
			return H.state;
		}
		log_ev(H.state, SPROF_HW_WINDOW, reason_ok, H.b30_seen);
		H.state = SPROF_HW_WINDOW;
		return H.state;
	}
	/* not opened: someone else owns the register */
	log_ev(H.state, SPROF_HW_OFF, reason_refused, H.b30_seen);
	H.state = SPROF_HW_OFF;
	return H.state;
}

/* ------------------------------------------------------------------ hooks */
static NO_INSTR void hw_zone_begin(uint32_t d)
{
	if (d >= ZD) return;
	H.zb_ok[d] = 0;
	if (!H.zone_on || !H.nzw || !win_enter()) return;
	for (uint32_t k = 0; k < H.nzw; k++) H.zb[d][k] = win_word(H.zw[k]);
	win_leave();
	H.zb_epoch[d] = H.epoch;
	H.zb_ok[d] = 1;
}

static NO_INSTR void hw_zone_end(uint32_t d, uint32_t ev_index, int recorded)
{
	if (d >= ZD || !H.zb_ok[d]) return;
	H.zb_ok[d] = 0;
	if (!win_enter()) return;
	uint32_t v[MAX_ZW];
	for (uint32_t k = 0; k < H.nzw; k++) v[k] = win_word(H.zw[k]);
	win_leave();
	if (H.zb_epoch[d] != H.epoch) return;
	H.last_z[0] = recorded ? ev_index : 0xFFFFFFFFu;
	for (uint32_t k = 0; k < MAX_ZW; k++) H.last_z[1 + k] = k < H.nzw ? v[k] - H.zb[d][k] : 0;
	if (!recorded) return;
	HwZone *z = &H.zr[H.zr_n++ & H.zr_mask];
	z->ev = ev_index;
	for (uint32_t k = 0; k < MAX_ZW; k++) z->d[k] = k < H.nzw ? v[k] - H.zb[d][k] : 0;
}

static NO_INSTR void hw_frame_begin(void)
{
	H.fb_ok = 0;
	if (H.reenable_req && H.state == SPROF_HW_WINDOW) {
		H.reenable_req = 0;
		int r = kcall(k_reenable, 0, 0);
		H.reenables++;
		log_ev(H.state, H.state, R_REENABLE, (uint32_t)r);
	}
	if (!win_enter()) return;
	H.fb_w0 = win_word(0);
	for (uint32_t k = 0; k < H.nfw; k++) H.fb[k] = win_word(H.fw[k]);
	win_leave();
	H.fb_epoch = H.epoch;
	H.fb_ok = 1;
	if (H.fb_w0 != 1u) H.reenable_req = 1;
}

static NO_INSTR uint32_t hw_frame_end(uint32_t fr_pos, uint32_t zones, int recorded)
{
	HwFrame e;
	memset(&e, 0, sizeof e);
	uint32_t cost = 0;
	if (H.state == SPROF_HW_WINDOW) {
		uint32_t w0 = 0, v[MAX_FW];
		if (win_enter()) {
			w0 = win_word(0);
			for (uint32_t k = 0; k < H.nfw; k++) v[k] = win_word(H.fw[k]);
			win_leave();
			if (H.fb_ok && H.fb_epoch == H.epoch) {
				for (uint32_t k = 0; k < H.nfw; k++) e.d[k] = v[k] - H.fb[k];
				if (H.fb_w0 != 1u || w0 != 1u) e.flags |= 1u;
			} else e.flags |= 4u;
			if (w0 != 1u) H.reenable_req = 1;
		} else e.flags |= 4u;
		cost = 2u * H.c_snap + (H.zone_on ? zones * H.c_zone : 0u);
	} else e.flags |= 4u;
	if (e.flags & 1u) H.invalid_frames++;
	H.last_fr = e;
	if (recorded && H.fr) H.fr[fr_pos & H.fr_mask] = e;
	return cost;
}

static NO_INSTR int put(int fd, const void *p, uint32_t n) { return sceIoWrite((SceUID)fd, p, n) == (int)n; }

static NO_INSTR int hw_save(int fd, uint32_t fr_first, uint32_t fr_last, uint32_t ev0, uint32_t ev1)
{
	uint32_t cf[16 + 2 * PERF_WORDS + MAX_FW + MAX_ZW];
	memset(cf, 0, sizeof cf);
	cf[0] = 1;                                   /* chunk version */
	cf[1] = (uint32_t)H.state;
	cf[2] = H.cfg.frame_words;
	cf[3] = H.cfg.zone_words;
	cf[4] = H.b30_seen;
	cf[5] = H.k1_orig;
	cf[6] = H.c_snap;
	cf[7] = H.c_zone;
	cf[8] = H.c_ksnap;
	cf[9] = H.fp_samples;
	cf[10] = H.reenables;
	cf[11] = H.invalid_frames;
	cf[12] = H.nfw;
	cf[13] = H.nzw;
	cf[14] = (uint32_t)H.zone_on;
	cf[15] = 0;                                  /* was the kernel fallback flag (removed in PROFV2 build 7) */
	memcpy(&cf[16], H.fp_sample_x10, sizeof H.fp_sample_x10);
	memcpy(&cf[16 + PERF_WORDS], H.fp_zone_x10, sizeof H.fp_zone_x10);
	memcpy(&cf[16 + 2 * PERF_WORDS], H.fw, sizeof H.fw);
	memcpy(&cf[16 + 2 * PERF_WORDS + MAX_FW], H.zw, sizeof H.zw);
	uint32_t n = sizeof cf;
	int ok = put(fd, "HWCF", 4) && put(fd, &n, 4) && put(fd, cf, n);
	uint32_t ne = H.ev_n < HWEV_N ? H.ev_n : HWEV_N;
	n = ne * sizeof(HwEv);
	ok = ok && put(fd, "HWEV", 4) && put(fd, &n, 4) && (!n || put(fd, H.ev, n));
	n = H.fr ? (fr_last - fr_first) * sizeof(HwFrame) : 0;
	ok = ok && put(fd, "HWFR", 4) && put(fd, &n, 4);
	for (uint32_t i = fr_first; H.fr && i < fr_last && ok; i++) ok = put(fd, &H.fr[i & H.fr_mask], sizeof(HwFrame));
	/* zone records whose event is in the saved window, rebased like the events */
	uint32_t zcap = H.zr ? H.zr_mask + 1 : 0, z0 = H.zr_n > zcap ? H.zr_n - zcap : 0, cnt = 0;
	for (uint32_t i = z0; i < H.zr_n; i++) { uint32_t e = H.zr[i & H.zr_mask].ev; if (e - ev0 < ev1 - ev0) cnt++; }
	n = cnt * sizeof(HwZone);
	ok = ok && put(fd, "HWZN", 4) && put(fd, &n, 4);
	for (uint32_t i = z0; i < H.zr_n && ok; i++) {
		HwZone z = H.zr[i & H.zr_mask];
		if (z.ev - ev0 >= ev1 - ev0) continue;
		z.ev -= ev0;
		ok = put(fd, &z, sizeof z);
	}
	return ok;
}

static NO_INSTR void hw_saved(void) { H.zr_n = 0; }

static NO_INSTR void hw_shutdown(void)
{
	close_all(R_CLOSE);
	if (H.pwr_thread >= 0) {
		if (H.pwr_slot >= 0) scePowerUnregisterCallback(H.pwr_slot);
		sceKernelTerminateDeleteThread(H.pwr_thread);
		H.pwr_thread = -1;
	}
	free(H.fr); free(H.zr);
	H.fr = 0; H.zr = 0;
	H.attached = 0;
}

static const sprof__hw_ops OPS = { hw_zone_begin, hw_zone_end, hw_frame_begin, hw_frame_end, hw_save, hw_saved,
                                   hw_shutdown };
/* counters off: no per-zone or per-frame hook at all, but the capture still says why (HWCF / HWEV) */
static const sprof__hw_ops OPS_OFF = { 0, 0, 0, 0, hw_save, hw_saved, hw_shutdown };

/* ------------------------------------------------------------------ power: strict suspend / resume */
static NO_INSTR int power_cb(int unknown, int flags, void *arg)
{
	(void)unknown; (void)arg;
	if (flags & (PSP_POWER_CB_POWER_SWITCH | PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)) {
		if (H.state != SPROF_HW_OFF || k_win_open || k_k1_on) {
			H.closed_for_suspend = 1;
			close_all(R_SUSPEND);
		}
	} else if ((flags & PSP_POWER_CB_RESUME_COMPLETE) && H.closed_for_suspend) {
		H.closed_for_suspend = 0;
		open_window(R_RESUME_OPEN, R_RESUME_REFUSED);
	}
	return 0;
}

static NO_INSTR int power_thread(SceSize args, void *argp)
{
	(void)args; (void)argp;
	SceUID cb = sceKernelCreateCallback("sprof_hw_power", power_cb, NULL);
	int slot = scePowerRegisterCallback(-1, cb);
	for (int s = 15; slot < 0 && s >= 8; s--) if (scePowerRegisterCallback(s, cb) >= 0) slot = s;
	H.pwr_slot = slot;
	sceKernelSleepThreadCB();
	return 0;
}

/* ------------------------------------------------------------------ calibration */
static NO_INSTR void snap20(uint32_t *d)
{
	for (uint32_t i = 0; i < PERF_WORDS; i++) d[i] = win_word(i);
}

static NO_INSTR void calibrate(void)
{
	uint32_t a[PERF_WORDS], b[PERF_WORDS], t0, best = 0xFFFFFFFFu;
	/* a frame-style snapshot (word 0 + the frame words) */
	for (int r = 0; r < 5; r++) {
		if (!win_enter()) return;
		t0 = now();
		for (int i = 0; i < 200; i++) { volatile uint32_t x = win_word(0); (void)x; for (uint32_t k = 0; k < H.nfw; k++) { volatile uint32_t y = win_word(H.fw[k]); (void)y; } }
		uint32_t t = now() - t0;
		win_leave();
		if (t < best) best = t;
	}
	H.c_snap = best * 1000u / 200u;

	/* the extra cost of a zone with counters, and an empty zone's own counter footprint */
	static sprof_zone_def zc = { "sprof2_hw.calibration", __FILE__, __LINE__, 0xFFFF };
	uint32_t m = sprof__ev_mark(), z0 = H.zr_n, ton = 0xFFFFFFFFu, toff = 0xFFFFFFFFu;
	for (int r = 0; r < 5; r++) {
		H.zone_on = 0;
		t0 = now();
		for (int i = 0; i < 200; i++) { sprof_zone_begin(&zc); sprof_zone_end(); }
		uint32_t t = now() - t0;
		if (t < toff) toff = t;
		H.zone_on = 1;
		t0 = now();
		for (int i = 0; i < 200; i++) { sprof_zone_begin(&zc); sprof_zone_end(); }
		t = now() - t0;
		if (t < ton) ton = t;
	}
	H.c_zone = ton > toff ? (ton - toff) * 1000u / 200u : 0;
	{
		/* empty-zone deltas, median of the last 200 records, per zone word (x10) */
		uint32_t n = H.zr_n - z0;
		if (n > 200) n = 200;
		for (uint32_t k = 0; k < H.nzw; k++) {
			static uint32_t v[200];
			for (uint32_t i = 0; i < n; i++) v[i] = H.zr[(H.zr_n - n + i) & H.zr_mask].d[k];
			for (uint32_t i = 1; i < n; i++) { uint32_t x = v[i], j = i; while (j && v[j - 1] > x) { v[j] = v[j - 1]; j--; } v[j] = x; }
			H.fp_zone_x10[H.zw[k]] = n ? (int32_t)(v[n / 2] * 10u) : 0;
		}
	}
	sprof__ev_rewind(m);
	H.zr_n = z0;
	H.zone_on = H.nzw > 0;

	/* one sample's counter footprint: the same work with the sampler at 4 kHz and without */
	if (!win_enter()) return;
	snap20(a); win_leave();
	sprof__burst(0, 60);
	if (!win_enter()) return;
	snap20(b); win_leave();
	int32_t off[PERF_WORDS];
	for (uint32_t i = 0; i < PERF_WORDS; i++) off[i] = (int32_t)(b[i] - a[i]);
	if (!win_enter()) return;
	snap20(a); win_leave();
	uint32_t ns = sprof__burst(4000, 60);
	if (!win_enter()) return;
	snap20(b); win_leave();
	H.fp_samples = ns;
	for (uint32_t i = 0; i < PERF_WORDS; i++)
		H.fp_sample_x10[i] = ns ? (int32_t)(((int64_t)(int32_t)(b[i] - a[i]) - off[i]) * 10 / (int32_t)ns) : 0;
}

/* ------------------------------------------------------------------ API */
void sprof_hw_default_config(sprof_hw_config *c)
{
	memset(c, 0, sizeof *c);
	c->frame_words = SPROF_HW_FRAME_DEFAULT;
	c->zone_words = SPROF_HW_ZONE_DEFAULT;
	c->zone_ring = 8192;
	c->power_callback = 1;
}

static NO_INSTR uint32_t pick(uint32_t mask, uint32_t *out, uint32_t max)
{
	uint32_t n = 0;
	for (uint32_t i = 1; i < PERF_WORDS && n < max; i++) if (mask & (1u << i)) out[n++] = i;
	return n;
}

static NO_INSTR int attach(const sprof_hw_config *c)
{
	if (H.attached || !sprof__frame_cap()) return -1;
	memset(&H, 0, sizeof H);
	H.pwr_thread = -1;
	H.pwr_slot = -1;
	H.close_back = 0x7FFFFFFFu;                  /* "never closed an open window" until a close does */
	if (c) H.cfg = *c; else sprof_hw_default_config(&H.cfg);
	H.nfw = pick(H.cfg.frame_words, H.fw, MAX_FW);
	H.nzw = pick(H.cfg.zone_words, H.zw, MAX_ZW);
	H.zone_on = H.nzw > 0;
	H.attached = 1;
	int out = 0;
	if (sceIoDevctl("kemulator:", 0x00000003, NULL, 0, &out, sizeof out) >= 0) {
		log_ev(SPROF_HW_OFF, SPROF_HW_OFF, R_EMULATOR, 0);
		sprof__hw_set(&OPS_OFF);
		return SPROF_HW_OFF;
	}
	uint32_t fcap = sprof__frame_cap(), zcap = 1;
	while (zcap * 2 <= (H.cfg.zone_ring ? H.cfg.zone_ring : 8192)) zcap *= 2;
	H.fr = (HwFrame *)calloc(fcap, sizeof(HwFrame));
	H.zr = H.nzw ? (HwZone *)calloc(zcap, sizeof(HwZone)) : 0;
	if (!H.fr || (H.nzw && !H.zr)) { free(H.fr); free(H.zr); H.fr = 0; H.zr = 0; return SPROF_HW_OFF; }
	H.fr_mask = fcap - 1;
	H.zr_mask = zcap - 1;
	open_window(R_OPEN, R_REFUSED);
	if (H.state == SPROF_HW_OFF) { sprof__hw_set(&OPS_OFF); return SPROF_HW_OFF; }
	sprof__hw_set(&OPS);
	calibrate();
	if (H.cfg.power_callback) {
		H.pwr_thread = sceKernelCreateThread("sprof_hw_power", power_thread, 0x11, 0x1000, PSP_THREAD_ATTR_USER, NULL);
		if (H.pwr_thread >= 0) sceKernelStartThread(H.pwr_thread, 0, NULL);
	}
	return H.state;
}

int sprof_hw_attach(const sprof_hw_config *c) { return attach(c); }

void sprof_hw_close(void) { if (H.attached) close_all(R_CLOSE); }

int sprof_hw_state(void) { return H.attached ? H.state : SPROF_HW_OFF; }

void sprof_hw_zone_counters(int on) { H.zone_on = on && H.nzw; }

/* ------------------------------------------------------------------ bench support (PSPBench PROFV2) */

int sprof_hw__clear_enable(void)                                                 /* H4: K1-W2 mid-run */
{
	if (H.state != SPROF_HW_WINDOW) return -1;
	log_ev(H.state, H.state, R_CLEAR_TEST, 0);
	return kcall(k_clear, 0, 0);
}

void sprof_hw__info(uint32_t out[12])
{
	out[0] = (uint32_t)sprof_hw_state();
	out[1] = H.b30_seen;
	out[2] = H.k1_orig;
	out[3] = H.close_back;
	out[4] = H.reenables;
	out[5] = H.invalid_frames;
	out[6] = H.ev_n;
	out[7] = H.c_snap;
	out[8] = H.c_zone;
	out[9] = H.c_ksnap;
	out[10] = H.fp_samples;
	out[11] = H.kernel_errors;
}

/* the last frame's counter deltas: flags, then the frame words in the order of the frame mask */
void sprof_hw__last_frame(uint32_t out[1 + MAX_FW])
{
	out[0] = H.last_fr.flags;
	memcpy(out + 1, H.last_fr.d, sizeof H.last_fr.d);
}

/* the last zone's counter deltas: its event index, then the zone words in the order of the zone mask */
void sprof_hw__last_zone(uint32_t out[1 + MAX_ZW]) { memcpy(out, H.last_z, sizeof H.last_z); }
