/*
 * GESAMPV - hardware validation for the gesamp GE-load sampler (profiler/gesamp.h).
 *
 * Every case runs a GE workload whose busy time is known from an independent
 * measurement ("truth") and compares it with what gesamp reports:
 *   truth  = frames x (the same draws baked into a CALL list, timed saturated)
 *            / wall time of the span (pipelined GE cost)
 *   iso    = the same with each draw's isolated latency (one draw per list, FINISH
 *            timestamp), i.e. including pipeline ramp-up per draw
 *   fe/sh/shd/ub = gesamp estimators (gesamp.h), rp = replay probe
 * plus a cost sweep over sampler priority/period, and three "microscope" tests of
 * GE behaviour the estimators depend on (SIGNAL timing, command-shadow order).
 *
 * Workload patterns are copied from GEBENCH (PSPBench, builds 1-5).
 * Runs automatically at boot (~25 s), shows the table, appends gesamp_log.txt
 * next to the EBOOT. START = run again. HOME = quit.
 *
 * PPSSPP only shows that this runs: its sceGeDrawSync(1) returns 3 for any active
 * list and its GE times are not real. Only numbers from a PSP count.
 */
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspdebug.h>
#include <pspctrl.h>
#include <psppower.h>
#include <pspge.h>
#include <pspgu.h>
#include <pspgum.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <pspiofilemgr.h>

#include "gesamp.h"

#define BUILD_NUM 2

PSP_MODULE_INFO("GESAMPV", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(4096);

/* ------------------------------------------------------------------ VRAM map */
#define VRAM_UNCACHED 0x44000000u
#define FB0_OFS   0x000000u   /* render target 5650 */
#define FB1_OFS   0x088000u   /* text screen 8888   */
#define ZB_OFS    0x110000u
#define MESH_OFS  0x155000u   /* small strips: 64 x 242 verts x 6 B = 92928 B */
#define BIG_OFS   0x1F8000u   /* big quads: 16 x 4 verts x 6 B */
#define SCR_W 480
#define SCR_H 272
#define BUF_W 512

#define VT6 (GU_VERTEX_16BIT | GU_TRANSFORM_3D)
#define SMALL_STRIPS 64
#define SMALL_VPS 242          /* 120 cells of 2 px -> 240 triangles of 2 px */
#define BIG_N 16

static unsigned char *const g_small = (unsigned char *)(VRAM_UNCACHED + MESH_OFS);
static unsigned char *const g_big = (unsigned char *)(VRAM_UNCACHED + BIG_OFS);

static unsigned int __attribute__((aligned(16))) setup_list[16384];
static unsigned int __attribute__((aligned(16))) frame_list[65536];
static unsigned int __attribute__((aligned(16))) pass_list[16384];
static unsigned int __attribute__((aligned(16))) xbig_list[4096];

static inline unsigned now_us(void) { return sceKernelGetSystemTimeLow(); }

/* ------------------------------------------------------------------ exit + GU callbacks */
static volatile int g_exit = 0;
static char g_dir[192] = ".";   /* the EBOOT's folder: log + screenshots */
static int start_research_sampler(void);
static int exit_cb(int a, int b, void *c) { (void)a; (void)b; (void)c; g_exit = 1; sceKernelExitGame(); return 0; }
static int cb_thread(SceSize args, void *argp)
{
	(void)args; (void)argp;
	int cbid = sceKernelCreateCallback("exit_cb", exit_cb, NULL);
	sceKernelRegisterExitCallback(cbid);
	sceKernelSleepThreadCB();
	return 0;
}

static volatile unsigned g_fin_t, g_fin_n;
static volatile unsigned g_sig_t[8], g_sig_n;
static void cb_finish(int id)
{
	(void)id;
	g_fin_t = now_us();
	g_fin_n = g_fin_n + 1;
	gesamp_note_finish();
}
static void cb_signal(int id)
{
	const unsigned n = g_sig_n;
	if (n < 8) g_sig_t[n] = now_us();
	g_sig_n = n + 1;
	gesamp_note_signal(id);
}

/* ------------------------------------------------------------------ meshes (GEBENCH patterns) */
static short s16x(float px) { int v = (int)((px / (SCR_W * 0.5f) - 1.0f) * 32768.0f); return (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
static short s16y(float py) { int v = (int)((1.0f - py / (SCR_H * 0.5f)) * 32768.0f); return (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
static void put6(unsigned char *p, float x, float y) { short *s = (short *)p; s[0] = s16x(x); s[1] = s16y(y); s[2] = 0; }

static void gen_meshes(void)
{
	int r, i;
	unsigned char *p = g_small;
	for (r = 0; r < SMALL_STRIPS; ++r) {
		const float yt = (float)(8 + r * 2), yb = yt + 2.0f;
		for (i = 0; i <= 120; ++i) {
			const float x = (float)(8 + i * 2);
			put6(p, x, yt); p += 6;
			put6(p, x, yb); p += 6;
		}
	}
	/* big quads: 240x136 px = 32640 px each (fill-bound: ~94 us at 349 Mpx/s, GEBENCH J16) */
	p = g_big;
	for (i = 0; i < BIG_N; ++i) {
		const float x0 = (float)((i & 1) * 240), y0 = (float)(((i >> 1) & 1) * 136);
		put6(p, x0, y0); p += 6;
		put6(p, x0, y0 + 136); p += 6;
		put6(p, x0 + 240, y0); p += 6;
		put6(p, x0 + 240, y0 + 136); p += 6;
	}
}

typedef struct { unsigned char type, idx; } Item;   /* type 0 = small strip, 1 = big quad */

static void draw_item(Item it)
{
	if (it.type == 0)
		sceGuDrawArray(GU_TRIANGLE_STRIP, VT6, SMALL_VPS, 0, g_small + (unsigned)(it.idx % SMALL_STRIPS) * SMALL_VPS * 6);
	else
		sceGuDrawArray(GU_TRIANGLE_STRIP, VT6, 4, 0, g_big + (unsigned)(it.idx % BIG_N) * 4 * 6);
}

/* ------------------------------------------------------------------ GE state */
static int g_face = GU_CCW;
static float g_cov_ccw, g_cov_cw;
static int g_probe_blind;

static void apply_state(int face)
{
	sceGuStart(GU_DIRECT, setup_list);
	sceGuDrawBuffer(GU_PSM_5650, (void *)FB0_OFS, BUF_W);
	sceGuDepthBuffer((void *)ZB_OFS, BUF_W);
	sceGuOffset(2048 - SCR_W / 2, 2048 - SCR_H / 2);
	sceGuViewport(2048, 2048, SCR_W, SCR_H);
	sceGuDepthRange(0, 65535);
	sceGuScissor(0, 0, SCR_W, SCR_H);
	sceGuEnable(GU_SCISSOR_TEST);
	sceGuEnable(GU_CLIP_PLANES);
	sceGuDisable(GU_BLEND);
	sceGuDisable(GU_ALPHA_TEST);
	sceGuDisable(GU_DITHER);
	sceGuDisable(GU_FOG);
	sceGuDisable(GU_TEXTURE_2D);
	sceGuDisable(GU_LIGHTING);
	sceGuDisable(GU_DEPTH_TEST);
	sceGuDepthMask(GU_TRUE);
	sceGuShadeModel(GU_SMOOTH);
	if (g_probe_blind) sceGuDisable(GU_CULL_FACE); else sceGuEnable(GU_CULL_FACE);
	sceGuFrontFace(face);
	sceGuColor(0xFF20C0FF);
	sceGumMatrixMode(GU_PROJECTION); sceGumLoadIdentity(); sceGumOrtho(-1, 1, -1, 1, -1, 1);
	sceGumMatrixMode(GU_VIEW); sceGumLoadIdentity();
	sceGumMatrixMode(GU_MODEL); sceGumLoadIdentity();
	sceGumUpdateMatrix();
	sceGuClearColor(0);
	sceGuClearDepth(65535);
	sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
	sceGuFinish();
	sceGuSync(0, 0);
}

static void bake(unsigned int *list, const Item *it, int n)
{
	int i;
	sceGuStart(GU_CALL, list);
	for (i = 0; i < n; ++i) draw_item(it[i]);
	sceGuFinish();
}

static unsigned timed_calls(const unsigned int *list, int reps)
{
	int k;
	const unsigned t0 = now_us();
	sceGuStart(GU_DIRECT, frame_list);
	for (k = 0; k < reps; ++k) sceGuCallList(list);
	sceGuFinish();
	sceGuSync(0, 0);
	return now_us() - t0;
}

static float coverage(void)
{
	const unsigned short *fb = (const unsigned short *)(VRAM_UNCACHED + FB0_OFS);
	int x, y, hit = 0, n = 0;
	for (y = 0; y < SCR_H; y += 2)
		for (x = 0; x < SCR_W; x += 2, ++n)
			if (fb[y * BUF_W + x]) ++hit;
	return 100.0f * (float)hit / (float)n;
}

static void calibrate_face(void)
{
	Item it[SMALL_STRIPS];
	int i;
	for (i = 0; i < SMALL_STRIPS; ++i) { it[i].type = 0; it[i].idx = (unsigned char)i; }
	bake(pass_list, it, SMALL_STRIPS);
	apply_state(GU_CCW); timed_calls(pass_list, 1); g_cov_ccw = coverage();
	apply_state(GU_CW);  timed_calls(pass_list, 1); g_cov_cw = coverage();
	g_probe_blind = g_cov_ccw < 1.0f && g_cov_cw < 1.0f;
	g_face = g_cov_ccw >= g_cov_cw ? GU_CCW : GU_CW;
	apply_state(g_face);
}

static void spin_us(unsigned us)
{
	const unsigned t0 = now_us();
	while (now_us() - t0 < us) { }
}

/* 2M-iteration CPU loop, x5, total us: the CPU-overhead yardstick. */
static unsigned cpu_work_us(void)
{
	unsigned total = 0;
	int k;
	for (k = 0; k < 5; ++k) {
		int n = 2000000;
		const unsigned t0 = now_us();
		__asm__ volatile(".set push\n\t.set noreorder\n1:\taddiu %0, %0, -1\n\tbnez %0, 1b\n\tnop\n\t.set pop\n" : "+r"(n));
		total += now_us() - t0;
	}
	return total;
}

/* ------------------------------------------------------------------ results */
typedef struct {
	const char *id;
	const char *desc;
	int frames;
	float truth, truth_iso;     /* % (-1 = n/a) */
	float twork_ms, iso_ms;     /* per frame */
	float wall_ms;              /* span minus replay time */
	gesamp_stats s;
	int rp_n, rp_ok, rp_last, rp_ctx;
	float rp_ms, rp_pct;        /* mean replay ms per frame, RP estimate % */
	float m1_truth, m1_samp;    /* attribution of small strips, % (-1 = n/a) */
} CaseRes;

#define NCASES 16
static CaseRes g_cases[NCASES];
static int g_ncases;

typedef struct {
	const char *id;
	int prio;
	unsigned period;
	int classify;
	float khz, cost_us, cpu_pct, cpu_loop_pct, ge_pct, duty_truth, duty_fe;
} CostRes;
#define NCOST 8
static CostRes g_cost[NCOST];
static int g_ncost;

static struct {
	float c_ms;                 /* block cost, baked */
	float sig0_ms, sig1_ms, fin_ms;
	int sig_n;
	float fe_ms, vlast_ms;      /* X2 */
	unsigned polls, vchanges;
	float iso_small_us, pipe_small_us, iso_big_us, pipe_big_us, lat0_us;
} g_x;

static float g_small_us, g_big_us;   /* pipelined cost per item */
static unsigned g_status_acc;         /* gesamp_status() after the accuracy suite (run_cost restarts gesamp) */

/* ------------------------------------------------------------------ truth helpers */
static float frame_work_us(const Item *it, int n)
{
	bake(pass_list, it, n);
	timed_calls(pass_list, 1);
	return (float)timed_calls(pass_list, 20) / 20.0f;
}

/* Isolated latency of one draw: one draw per list, FINISH callback time minus the
 * time the draw was exposed. type -1 = empty list (FINISH latency alone). */
static float iso_latency_us(int type)
{
	unsigned sum = 0, got = 0;
	int k;
	for (k = 0; k < 32; ++k) {
		const unsigned n0 = g_fin_n;
		Item it;
		unsigned tx;
		it.type = (unsigned char)(type < 0 ? 0 : type);
		it.idx = (unsigned char)k;
		sceGuStart(GU_DIRECT, frame_list);
		if (type >= 0) draw_item(it);
		tx = now_us();
		sceGuFinish();
		sceGuSync(0, 0);
		{   /* the FINISH callback may run after sceGuSync returns */
			const unsigned tw = now_us();
			while (g_fin_n == n0 && now_us() - tw < 500) { }
		}
		if (g_fin_n != n0) { sum += g_fin_t - tx; ++got; }
	}
	return got ? (float)sum / (float)got : -1.0f;
}

/* ------------------------------------------------------------------ frame runner */
typedef struct {
	int frames;
	unsigned spin;        /* after each draw */
	unsigned tail;        /* before sceGuFinish */
	int sig_after;        /* SIGNAL after this item index, -1 = none */
	int replay_every;     /* request a replay every N frames, 0 = never */
} RunSpec;

static void run_frames(CaseRes *o, const Item *it, int n, const RunSpec *rs)
{
	gesamp_counters a, b;
	unsigned replay_wall = 0;
	float rp_sum = 0;
	int f, i;
	o->rp_n = o->rp_ok = 0;
	o->rp_last = 0;
	gesamp_reset_drain();
	gesamp_snapshot(&a);
	for (f = 0; f < rs->frames && !g_exit; ++f) {
		const int replay = rs->replay_every && (f % rs->replay_every) == rs->replay_every - 1;
		if (replay) gesamp_request_replay();
		gesamp_frame_begin();
		sceGuStart(GU_DIRECT, frame_list);
		for (i = 0; i < n; ++i) {
			draw_item(it[i]);
			if (i == rs->sig_after) sceGuSignal(GU_BEHAVIOR_CONTINUE, 0x1234);
			if (rs->spin) spin_us(rs->spin);
		}
		if (rs->tail) spin_us(rs->tail);
		sceGuFinish();
		sceGuSync(0, 0);
		{
			const unsigned t0 = now_us();
			gesamp_frame_end();
			if (replay) {
				const gesamp_replay *r = gesamp_last_replay();
				replay_wall += now_us() - t0;
				o->rp_n++;
				o->rp_last = r->status;
				o->rp_ctx = r->context;
				if (r->status == GESAMP_REPLAY_OK) { o->rp_ok++; rp_sum += r->replay_ms; }
			}
		}
	}
	gesamp_snapshot(&b);
	gesamp_diff(&a, &b, &o->s);
	o->frames = f;
	o->wall_ms = (float)(b.time_us - a.time_us - replay_wall) / 1000.0f;
	o->rp_ms = o->rp_ok ? rp_sum / (float)o->rp_ok : -1.0f;
	o->rp_pct = (o->rp_ok && o->wall_ms > 0) ? 100.0f * o->rp_ms * (float)f / o->wall_ms : -1.0f;
}

static CaseRes *new_case(const char *id, const char *desc)
{
	CaseRes *c = &g_cases[g_ncases < NCASES ? g_ncases++ : NCASES - 1];
	memset(c, 0, sizeof(*c));
	c->id = id;
	c->desc = desc;
	c->truth_iso = -1;
	c->rp_ms = c->rp_pct = -1;
	c->m1_truth = c->m1_samp = -1;
	return c;
}

/* Frame case: truth from the baked frame, iso from per-item isolated latency. */
static void frame_case(const char *id, const char *desc, const Item *it, int n, const RunSpec *rs)
{
	CaseRes *c = new_case(id, desc);
	int i, ns = 0, nb = 0;
	for (i = 0; i < n; ++i) { if (it[i].type) ++nb; else ++ns; }
	c->twork_ms = frame_work_us(it, n) / 1000.0f;
	c->iso_ms = (ns * g_x.iso_small_us + nb * g_x.iso_big_us) / 1000.0f;
	run_frames(c, it, n, rs);
	if (c->wall_ms > 0) {
		c->truth = 100.0f * c->twork_ms * (float)c->frames / c->wall_ms;
		c->truth_iso = 100.0f * c->iso_ms * (float)c->frames / c->wall_ms;
	}
}

static void status_line(const char *what)
{
	pspDebugScreenSetXY(0, 2);
	pspDebugScreenPrintf("running %-40s\n", what);
}

/* ------------------------------------------------------------------ accuracy suite */
static Item g_items[512];

static int fill_items(int nbig, int nsmall, int alternate)
{
	int n = 0, i;
	if (alternate) {
		for (i = 0; i < nsmall; ++i) {
			g_items[n].type = 0; g_items[n].idx = (unsigned char)i; ++n;
			g_items[n].type = 1; g_items[n].idx = (unsigned char)i; ++n;
		}
		return n;
	}
	for (i = 0; i < nbig; ++i) { g_items[n].type = 1; g_items[n].idx = (unsigned char)i; ++n; }
	for (i = 0; i < nsmall; ++i) { g_items[n].type = 0; g_items[n].idx = (unsigned char)i; ++n; }
	return n;
}

static void span_case_idle(void)
{
	CaseRes *c = new_case("C0", "idle 300 ms");
	gesamp_counters a, b;
	gesamp_snapshot(&a);
	sceKernelDelayThread(300000);
	gesamp_snapshot(&b);
	gesamp_diff(&a, &b, &c->s);
	c->wall_ms = c->s.elapsed_ms;
	c->truth = 0;
}

static void span_case_saturated(void)
{
	CaseRes *c = new_case("C1", "saturated: baked small x400");
	gesamp_counters a, b;
	int n = fill_items(0, SMALL_STRIPS, 0);
	bake(pass_list, g_items, n);
	timed_calls(pass_list, 1);
	gesamp_snapshot(&a);
	timed_calls(pass_list, 400);
	gesamp_snapshot(&b);
	gesamp_diff(&a, &b, &c->s);
	c->wall_ms = c->s.elapsed_ms;
	c->truth = 100;
}

static void span_case_duty(CaseRes *c, unsigned ge_us_target, unsigned spin, int reps)
{
	gesamp_counters a, b;
	unsigned ge = 0;
	int k, n = fill_items(0, SMALL_STRIPS, 0);
	const int passes = (int)((float)ge_us_target / (g_small_us * SMALL_STRIPS) + 0.5f);
	bake(pass_list, g_items, n);
	gesamp_snapshot(&a);
	for (k = 0; k < reps; ++k) {
		ge += timed_calls(pass_list, passes > 0 ? passes : 1);
		spin_us(spin);
	}
	gesamp_snapshot(&b);
	gesamp_diff(&a, &b, &c->s);
	c->wall_ms = c->s.elapsed_ms;
	c->truth = c->wall_ms > 0 ? 100.0f * (float)ge / 1000.0f / c->wall_ms : 0;
}

static void attribution_saturated(void)
{
	CaseRes *c = new_case("A9", "saturated attribution 64s+16b");
	gesamp_counters a, b;
	int n = fill_items(BIG_N, SMALL_STRIPS, 0);
	float t_small, t_big;
	t_small = frame_work_us(g_items + BIG_N, SMALL_STRIPS);
	t_big = frame_work_us(g_items, BIG_N);
	bake(pass_list, g_items, n);
	timed_calls(pass_list, 1);
	gesamp_snapshot(&a);
	timed_calls(pass_list, 60);
	gesamp_snapshot(&b);
	gesamp_diff(&a, &b, &c->s);
	c->wall_ms = c->s.elapsed_ms;
	c->truth = 100;
	c->twork_ms = (t_small + t_big) / 1000.0f;
	c->m1_truth = 100.0f * t_small / (t_small + t_big);
	c->m1_samp = c->s.busy_attributed ? 100.0f * (float)c->s.range[0] / (float)c->s.busy_attributed : -1;
}

static void run_accuracy(void)
{
	RunSpec rs;
	int n;

	status_line("C0-C2 idle / saturated / duty");
	span_case_idle();
	span_case_saturated();
	span_case_duty(new_case("C2", "duty: 4 ms GE / 4 ms CPU"), 4000, 4000, 50);

	memset(&rs, 0, sizeof(rs));
	rs.sig_after = -1;

	status_line("C3 starved small strips");
	n = fill_items(0, 120, 0);
	rs.frames = 30; rs.spin = 60; rs.replay_every = 5;
	frame_case("C3", "starved: 120 small, 60 us spin", g_items, n, &rs);

	status_line("C3raw stall fix off");
	gesamp_set_stall_fix(0);
	rs.frames = 10; rs.replay_every = 5;
	frame_case("C3raw", "C3 with raw libgu stall ptrs", g_items, n, &rs);
	gesamp_set_stall_fix(1);

	status_line("C4 starved dense");
	rs.frames = 30; rs.spin = 15; rs.replay_every = 5;
	frame_case("C4", "starved: 120 small, 15 us spin", g_items, n, &rs);

	status_line("C5 fill-bound starved");
	n = fill_items(40, 0, 0);
	rs.frames = 30; rs.spin = 150; rs.replay_every = 5;
	frame_case("C5", "fill: 40 big quads, 150 us spin", g_items, n, &rs);

	status_line("C5d fill-bound dense");
	rs.spin = 40; rs.replay_every = 5;
	frame_case("C5d", "fill: 40 big quads, 40 us spin", g_items, n, &rs);

	status_line("C6 mixed");
	n = fill_items(8, 80, 0);
	rs.frames = 30; rs.spin = 40; rs.replay_every = 5;
	frame_case("C6", "mixed: 8 big + 80 small, 40 us", g_items, n, &rs);

	status_line("C6s mixed + signal");
	rs.sig_after = 7; rs.replay_every = 5;
	frame_case("C6s", "C6 + SIGNAL after the big quads", g_items, n, &rs);
	rs.sig_after = -1;

	status_line("C7 censored drain");
	n = fill_items(0, 120, 0);
	rs.frames = 30; rs.spin = 60; rs.tail = 600;
	frame_case("C7", "C3 + 600 us before sceGuFinish", g_items, n, &rs);
	rs.tail = 0;

	status_line("C8 starved attribution");
	n = fill_items(0, 40, 1);
	rs.frames = 30; rs.spin = 50;
	{
		CaseRes *c;
		float t_small, t_big;
		Item tmp[64];
		int i, k = 0;
		for (i = 0; i < 40; ++i) { tmp[k].type = 0; tmp[k].idx = (unsigned char)i; ++k; }
		t_small = frame_work_us(tmp, k);
		for (i = 0; i < 40; ++i) { tmp[i].type = 1; tmp[i].idx = (unsigned char)i; }
		t_big = frame_work_us(tmp, 40);
		frame_case("C8", "starved attribution: 40 s / 40 b", g_items, n, &rs);
		c = &g_cases[g_ncases - 1];
		c->m1_truth = 100.0f * t_small / (t_small + t_big);
		c->m1_samp = c->s.busy_attributed ? 100.0f * (float)c->s.range[0] / (float)c->s.busy_attributed : -1;
	}

	status_line("A9 saturated attribution");
	attribution_saturated();
}

/* ------------------------------------------------------------------ microscope */
static void run_microscope(void)
{
	Item it[24];
	int i;
	gesamp_set_active(0);
	status_line("X3 isolated latency");
	g_x.lat0_us = iso_latency_us(-1);
	g_x.iso_small_us = iso_latency_us(0) - g_x.lat0_us;
	g_x.iso_big_us = iso_latency_us(1) - g_x.lat0_us;
	for (i = 0; i < SMALL_STRIPS; ++i) { g_items[i].type = 0; g_items[i].idx = (unsigned char)i; }
	g_small_us = g_x.pipe_small_us = frame_work_us(g_items, SMALL_STRIPS) / SMALL_STRIPS;
	for (i = 0; i < BIG_N; ++i) { g_items[i].type = 1; g_items[i].idx = (unsigned char)i; }
	g_big_us = g_x.pipe_big_us = frame_work_us(g_items, BIG_N) / BIG_N;

	/* block of 24 big quads, each with its own VADDR */
	for (i = 0; i < 24; ++i) { it[i].type = 1; it[i].idx = (unsigned char)i; }
	bake(xbig_list, it, 24);
	timed_calls(xbig_list, 1);
	g_x.c_ms = (float)timed_calls(xbig_list, 10) / 10000.0f;

	/* X1: SIGNAL before/after the block, FINISH after. Whole list exposed in a few us. */
	status_line("X1 signal timing");
	{
		unsigned t0;
		g_sig_n = 0;
		t0 = now_us();
		sceGuStart(GU_DIRECT, frame_list);
		sceGuSignal(GU_BEHAVIOR_CONTINUE, 0x100);
		sceGuCallList(xbig_list);
		sceGuSignal(GU_BEHAVIOR_CONTINUE, 0x101);
		sceGuFinish();
		sceGuSync(0, 0);
		g_x.sig_n = (int)g_sig_n;
		g_x.sig0_ms = g_sig_n > 0 ? (float)(g_sig_t[0] - t0) / 1000.0f : -1;
		g_x.sig1_ms = g_sig_n > 1 ? (float)(g_sig_t[1] - t0) / 1000.0f : -1;
		g_x.fin_ms = (float)(g_fin_t - t0) / 1000.0f;
	}

	/* X2: expose the block (CALL), then poll the front-end state and the VADDR shadow. */
	status_line("X2 front-end lead / shadow order");
	{
		const unsigned vlast = ((unsigned)(g_big + (23 % BIG_N) * 4 * 6)) & 0xFFFFFFu;
		const unsigned limit = (unsigned)(g_x.c_ms * 3000.0f) + 2000u;
		unsigned t0, t, lastv = 0xFFFFFFFFu, polls = 0, vch = 0, t_fe = 0, t_vl = 0;
		sceGuStart(GU_DIRECT, frame_list);
		sceGuCallList(xbig_list);
		t0 = now_us();
		do {
			const int st = sceGeDrawSync(1);
			const unsigned v = (unsigned)sceGeGetCmd(1) & 0xFFFFFFu;
			t = now_us() - t0;
			if (st == 3 && !t_fe) t_fe = t ? t : 1;
			if (v != lastv) { lastv = v; ++vch; if (v == vlast && !t_vl) t_vl = t ? t : 1; }
			++polls;
		} while (t < limit);
		sceGuFinish();
		sceGuSync(0, 0);
		g_x.fe_ms = t_fe ? (float)t_fe / 1000.0f : -1;
		g_x.vlast_ms = t_vl ? (float)t_vl / 1000.0f : -1;
		g_x.polls = polls;
		g_x.vchanges = vch;
	}
	gesamp_set_active(1);
}

/* ------------------------------------------------------------------ cost sweep */
static void run_cost(void)
{
	static const struct { const char *id; int prio; unsigned period; int classify; } cfgs[] = {
		{ "p11/50",   0x11,   50, 1 },
		{ "p11/100",  0x11,  100, 1 },
		{ "p11/200",  0x11,  200, 1 },
		{ "p11/500",  0x11,  500, 1 },
		{ "p11/1000", 0x11, 1000, 1 },
		{ "p11/100L", 0x11,  100, 0 },   /* level 1 only: no shadows, no attribution */
		{ "p30/100",  0x30,  100, 1 },   /* below the main thread (0x20) */
	};
	unsigned base_loop, base_ge, k;
	int n = fill_items(0, SMALL_STRIPS, 0);
	bake(pass_list, g_items, n);
	timed_calls(pass_list, 1);

	gesamp_stop();
	status_line("cost baseline (no sampler)");
	base_loop = cpu_work_us();
	base_ge = timed_calls(pass_list, 200);

	g_ncost = 0;
	for (k = 0; k < sizeof(cfgs) / sizeof(cfgs[0]) && !g_exit; ++k) {
		gesamp_config cfg;
		CostRes *r = &g_cost[g_ncost++];
		CaseRes tmp;
		gesamp_counters a, b;
		gesamp_stats st;
		unsigned loop, ge;
		status_line(cfgs[k].id);
		gesamp_default_config(&cfg);
		cfg.priority = cfgs[k].prio;
		cfg.period_us = cfgs[k].period;
		cfg.classify_stalls = cfgs[k].classify;
		cfg.attribution = cfgs[k].classify;
		memset(r, 0, sizeof(*r));
		r->id = cfgs[k].id; r->prio = cfg.priority; r->period = cfg.period_us; r->classify = cfg.classify_stalls;
		if (!gesamp_start(&cfg)) continue;
		gesamp_snapshot(&a);
		loop = cpu_work_us();
		gesamp_snapshot(&b);
		gesamp_diff(&a, &b, &st);
		r->khz = st.rate_khz;
		r->cost_us = st.sample_cost_us;
		r->cpu_pct = st.sampler_cpu_pct;
		r->cpu_loop_pct = 100.0f * ((float)loop / (float)base_loop - 1.0f);
		ge = timed_calls(pass_list, 200);
		r->ge_pct = 100.0f * ((float)base_ge / (float)ge - 1.0f);   /* throughput change */
		memset(&tmp, 0, sizeof(tmp));
		span_case_duty(&tmp, 2000, 2000, 50);
		r->duty_truth = tmp.truth;
		r->duty_fe = tmp.s.fe_pct;
		gesamp_stop();
	}
	start_research_sampler();
}

/* ------------------------------------------------------------------ output */
static const char *rp_name(int s)
{
	switch (s) {
	case GESAMP_REPLAY_OK: return "ok";
	case GESAMP_REPLAY_NONE: return "-";
	case GESAMP_REPLAY_NO_LISTS: return "nolist";
	case GESAMP_REPLAY_NOT_CLOSED: return "open";
	case GESAMP_REPLAY_UNSAFE: return "unsafe";
	case GESAMP_REPLAY_TOO_MANY: return "many";
	case GESAMP_REPLAY_ENQUEUE: return "enq";
	case GESAMP_REPLAY_BUSY: return "busy";
	case GESAMP_REPLAY_NO_WRAPS: return "nowrap";
	case GESAMP_REPLAY_CONTEXT: return "ctx";
	default: return "?";
	}
}

static void print_results(void)
{
	int i;
	const unsigned st = g_status_acc;
	pspDebugScreenClear();
	pspDebugScreenSetXY(0, 0);
	pspDebugScreenSetTextColor(0xFFFFFFFF);
	pspDebugScreenPrintf("GESAMPV build %d - gesamp GE-load sampler validation\n", BUILD_NUM);
	pspDebugScreenPrintf("status %03X wraps=%d stall=%d fin=%d drain=%d face=%s%s\n", st,
		!!(st & GESAMP_ST_WRAPS), !!(st & GESAMP_ST_STALL_SEEN), !!(st & GESAMP_ST_FINISH_SEEN),
		!!(st & GESAMP_ST_DRAIN_VALID), g_face == GU_CCW ? "CCW" : "CW", g_probe_blind ? " BLIND" : "");
	pspDebugScreenPrintf("id     truth  iso   fe    sh*  shd*   ub   RP  drn  m1 t/s\n");
	for (i = 0; i < g_ncases; ++i) {
		const CaseRes *c = &g_cases[i];
		/* colour by the estimator the module recommends: replay where it ran, else fe */
		const float err = (c->rp_pct >= 0 ? c->rp_pct : c->s.fe_pct) - c->truth;
		pspDebugScreenSetTextColor(err < 5.0f && err > -5.0f ? 0xFF00FF00 : 0xFF00FFFF);
		pspDebugScreenPrintf("%-5s %5.1f %5.1f %5.1f %5.1f %5.1f %5.1f %5.1f %4.0f",
			c->id, c->truth, c->truth_iso, c->s.fe_pct, c->s.sh_pct, c->s.shd_pct, c->s.ub_pct,
			c->rp_pct, c->s.drain_us);
		if (c->m1_truth >= 0) pspDebugScreenPrintf(" %.0f/%.0f", c->m1_truth, c->m1_samp);
		pspDebugScreenPrintf("\n");
	}
	pspDebugScreenSetTextColor(0xFFFFFFFF);
	pspDebugScreenPrintf("cost    kHz  us/smp cpu%%  loop%% ge%%  duty t/fe\n");
	for (i = 0; i < g_ncost; ++i) {
		const CostRes *r = &g_cost[i];
		pspDebugScreenPrintf("%-8s %4.1f %5.2f %5.2f %5.2f %5.2f %4.1f/%4.1f\n", r->id, r->khz, r->cost_us,
			r->cpu_pct, r->cpu_loop_pct, r->ge_pct, r->duty_truth, r->duty_fe);
	}
	pspDebugScreenPrintf("X1 block %.2fms sig0 %.2f sig1 %.2f fin %.2f (n=%d)\n",
		g_x.c_ms, g_x.sig0_ms, g_x.sig1_ms, g_x.fin_ms, g_x.sig_n);
	pspDebugScreenPrintf("X2 front-end stall at %.2fms, last VADDR at %.2fms\n", g_x.fe_ms, g_x.vlast_ms);
	pspDebugScreenPrintf("X3 per draw us: small iso %.1f pipe %.1f, big iso %.1f pipe %.1f\n",
		g_x.iso_small_us, g_x.pipe_small_us, g_x.iso_big_us, g_x.pipe_big_us);
	pspDebugScreenPrintf("done. log: gesamp_log.txt\n");
	pspDebugScreenPrintf("SELECT = screenshot  START = run again  HOME = quit\n");
}

static void write_log(void)
{
	int i, k;
	char path[224];
	FILE *f;
	snprintf(path, sizeof(path), "%s/gesamp_log.txt", g_dir);
	f = fopen(path, "a");
	if (!f) return;
	fprintf(f, "=== GESAMPV build %d ===\n", BUILD_NUM);
	fprintf(f, "status=0x%03X (after accuracy suite); cpu=%d bus=%d; face=%s cov_ccw=%.2f cov_cw=%.2f blind=%d\n", g_status_acc,
		scePowerGetCpuClockFrequencyInt(), scePowerGetBusClockFrequencyInt(),
		g_face == GU_CCW ? "CCW" : "CW", g_cov_ccw, g_cov_cw, g_probe_blind);
	fprintf(f, "per_draw_us: small_iso=%.2f small_pipe=%.2f big_iso=%.2f big_pipe=%.2f finish_lat0=%.2f\n",
		g_x.iso_small_us, g_x.pipe_small_us, g_x.iso_big_us, g_x.pipe_big_us, g_x.lat0_us);
	fprintf(f, "X1 block_ms=%.3f sig0_ms=%.3f sig1_ms=%.3f fin_ms=%.3f sig_n=%d\n",
		g_x.c_ms, g_x.sig0_ms, g_x.sig1_ms, g_x.fin_ms, g_x.sig_n);
	fprintf(f, "X2 frontend_stall_ms=%.3f last_vaddr_ms=%.3f polls=%u vaddr_changes=%u\n",
		g_x.fe_ms, g_x.vlast_ms, g_x.polls, g_x.vchanges);
	fprintf(f, "case;desc;frames;wall_ms;truth_pct;truth_iso_pct;twork_ms;iso_ms;samples;rate_khz;"
		"drawing;stalling;done;queued;fe;sh;shd;ub;drain_us;drain_obs;drain_cens;exposures;prim_exp;"
		"sample_us;wrap_us;rp_n;rp_ok;rp_last;rp_ctx;rp_ms;rp_pct;m1_truth;m1_samp;age_hist(<8,<16..<8192,>=8192)\n");
	for (i = 0; i < g_ncases; ++i) {
		const CaseRes *c = &g_cases[i];
		const gesamp_stats *s = &c->s;
		fprintf(f, "%s;%s;%d;%.2f;%.2f;%.2f;%.4f;%.4f;%u;%.2f;%.2f;%.2f;%.2f;%.2f;%.2f;%.2f;%.2f;%.2f;%.1f;%u;%u;%u;%u;"
			"%.2f;%.2f;%d;%d;%s;%d;%.4f;%.2f;%.2f;%.2f;",
			c->id, c->desc, c->frames, c->wall_ms, c->truth, c->truth_iso, c->twork_ms, c->iso_ms,
			s->samples, s->rate_khz, s->drawing_pct, s->stalling_pct, s->done_pct, s->queued_pct,
			s->fe_pct, s->sh_pct, s->shd_pct, s->ub_pct, s->drain_us, s->drain_obs, s->drain_censored,
			s->exposures, s->prim_exposures, s->sample_cost_us, s->wrap_cost_us,
			c->rp_n, c->rp_ok, rp_name(c->rp_last), c->rp_ctx, c->rp_ms, c->rp_pct, c->m1_truth, c->m1_samp);
		for (k = 0; k < GESAMP_AGE_BUCKETS; ++k) fprintf(f, "%u%s", s->age_hist[k], k + 1 < GESAMP_AGE_BUCKETS ? "," : "\n");
	}
	fprintf(f, "cost;prio;period_us;classify;rate_khz;sample_us;sampler_cpu_pct;cpu_loop_slowdown_pct;ge_throughput_change_pct;duty_truth;duty_fe\n");
	for (i = 0; i < g_ncost; ++i) {
		const CostRes *r = &g_cost[i];
		fprintf(f, "%s;0x%02X;%u;%d;%.2f;%.3f;%.3f;%.3f;%.3f;%.2f;%.2f\n", r->id, r->prio, r->period, r->classify,
			r->khz, r->cost_us, r->cpu_pct, r->cpu_loop_pct, r->ge_pct, r->duty_truth, r->duty_fe);
	}
	fprintf(f, "\n");
	fclose(f);
}

/* ------------------------------------------------------------------ screenshot
 * SELECT saves the text screen to shotNNN.bmp next to the EBOOT (480x272, 24-bit BMP).
 * The next free number comes from ONE sceIoDopen listing: every open/stat on a Memory
 * Stick costs ~15-18 ms on hardware (MSBENCH), so no probing name by name. */

static int next_shot_index(void)
{
	SceIoDirent e;
	int best = -1;
	const SceUID d = sceIoDopen(g_dir);
	if (d < 0) return 0;
	memset(&e, 0, sizeof(e));
	while (sceIoDread(d, &e) > 0) {
		const char *n = e.d_name;
		if (tolower((unsigned char)n[0]) == 's' && tolower((unsigned char)n[1]) == 'h' &&
		    tolower((unsigned char)n[2]) == 'o' && tolower((unsigned char)n[3]) == 't' &&
		    isdigit((unsigned char)n[4]) && isdigit((unsigned char)n[5]) && isdigit((unsigned char)n[6])) {
			const int v = (n[4] - '0') * 100 + (n[5] - '0') * 10 + (n[6] - '0');
			if (v > best) best = v;
		}
		memset(&e, 0, sizeof(e));
	}
	sceIoDclose(d);
	return best + 1;
}

static int save_screenshot(void)
{
	static unsigned char img[54 + SCR_W * 3 * SCR_H];
	const unsigned *fb = (const unsigned *)(VRAM_UNCACHED + FB1_OFS);   /* text screen, 8888 */
	const unsigned pix = SCR_W * 3 * SCR_H, size = 54 + pix;
	const unsigned off = 54, dib = 40, planes_bpp = 1u | (24u << 16);
	const int w = SCR_W, h = SCR_H;
	char name[224];
	int idx = next_shot_index(), x, y, ok;
	FILE *f;
	if (idx > 999) return -1;
	snprintf(name, sizeof(name), "%s/shot%03d.bmp", g_dir, idx);
	memset(img, 0, 54);
	img[0] = 'B'; img[1] = 'M';
	memcpy(img + 2, &size, 4); memcpy(img + 10, &off, 4); memcpy(img + 14, &dib, 4);
	memcpy(img + 18, &w, 4); memcpy(img + 22, &h, 4); memcpy(img + 26, &planes_bpp, 4);
	memcpy(img + 34, &pix, 4);
	for (y = 0; y < SCR_H; ++y) {                     /* BMP rows are bottom-up */
		unsigned char *row = img + 54 + (unsigned)(SCR_H - 1 - y) * SCR_W * 3;
		for (x = 0; x < SCR_W; ++x) {
			const unsigned c = fb[y * BUF_W + x];       /* 0xAABBGGRR */
			row[x * 3 + 0] = (unsigned char)(c >> 16);
			row[x * 3 + 1] = (unsigned char)(c >> 8);
			row[x * 3 + 2] = (unsigned char)c;
		}
	}
	f = fopen(name, "wb");
	if (!f) return -1;
	ok = fwrite(img, 1, sizeof(img), f) == sizeof(img);
	ok = (fclose(f) == 0) && ok;
	return ok ? idx : -1;
}

static void screenshot_results(void)
{
	const int idx = save_screenshot();
	pspDebugScreenSetXY(0, 30);
	pspDebugScreenSetTextColor(0xFFFFFFFF);
	if (idx >= 0) pspDebugScreenPrintf("saved shot%03d.bmp           \n", idx);
	else pspDebugScreenPrintf("screenshot FAILED           \n");
}

/* The accuracy suite runs the research configuration of build 1: 100 us, shadows and
 * attribution on, so sh/shd/attribution stay comparable across builds. */
static int start_research_sampler(void)
{
	gesamp_config cfg;
	gesamp_default_config(&cfg);
	cfg.period_us = 100;
	cfg.classify_stalls = 1;
	cfg.attribution = 1;
	return gesamp_start(&cfg);
}

static void run_all(void)
{
	g_ncases = 0;
	pspDebugScreenClear();
	pspDebugScreenSetXY(0, 0);
	pspDebugScreenPrintf("GESAMPV build %d - running (~25 s), do not press anything\n", BUILD_NUM);
	gesamp_clear_ranges();
	gesamp_add_range(g_small, SMALL_STRIPS * SMALL_VPS * 6, "small strips");
	gesamp_add_range(g_big, BIG_N * 4 * 6, "big quads");
	calibrate_face();
	run_microscope();
	run_accuracy();
	g_status_acc = gesamp_status();
	run_cost();
	print_results();
	write_log();
}

int main(int argc, char **argv)
{
	SceCtrlData pad;
	unsigned old = 0;
	int th = sceKernelCreateThread("cb_thread", cb_thread, 0x11, 0xFA0, 0, 0);
	if (th >= 0) sceKernelStartThread(th, 0, 0);

	sceGuInit();
	sceGuSetCallback(GU_CALLBACK_SIGNAL, cb_signal);
	sceGuSetCallback(GU_CALLBACK_FINISH, cb_finish);
	sceGuStart(GU_DIRECT, setup_list);
	sceGuDrawBuffer(GU_PSM_5650, (void *)FB0_OFS, BUF_W);
	sceGuDispBuffer(SCR_W, SCR_H, (void *)FB1_OFS, BUF_W);
	sceGuDepthBuffer((void *)ZB_OFS, BUF_W);
	sceGuFinish();
	sceGuSync(0, 0);
	sceDisplayWaitVblankStart();
	sceGuDisplay(GU_TRUE);
	sceDisplaySetMode(0, SCR_W, SCR_H);
	pspDebugScreenInitEx((void *)(VRAM_UNCACHED + FB1_OFS), PSP_DISPLAY_PIXEL_FORMAT_8888, 0);
	sceDisplaySetFrameBuf((void *)(VRAM_UNCACHED + FB1_OFS), BUF_W, PSP_DISPLAY_PIXEL_FORMAT_8888, PSP_DISPLAY_SETBUF_NEXTFRAME);

	sceCtrlSetSamplingCycle(0);
	sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);
	sceCtrlReadBufferPositive(&pad, 1);
	if (!(pad.Buttons & PSP_CTRL_RTRIGGER)) scePowerSetClockFrequency(333, 333, 166);

	if (argc > 0 && argv[0]) {   /* ms0:/PSP/GAME/GESAMPV/EBOOT.PBP -> its folder */
		const char *slash = strrchr(argv[0], '/');
		if (slash && (size_t)(slash - argv[0]) < sizeof(g_dir)) {
			memcpy(g_dir, argv[0], (size_t)(slash - argv[0]));
			g_dir[slash - argv[0]] = 0;
		}
	}
	gen_meshes();
	if (!start_research_sampler()) {
		pspDebugScreenPrintf("gesamp_start FAILED (status %X)\n", gesamp_status());
		sceKernelSleepThread();
	}
	run_all();
#ifdef GESAMPV_SMOKE
	screenshot_results();   /* emulator smoke build: exercise the BMP writer */
#endif

	while (!g_exit) {
		sceCtrlReadBufferPositive(&pad, 1);
		if ((pad.Buttons & PSP_CTRL_START) && !(old & PSP_CTRL_START)) run_all();
		if ((pad.Buttons & PSP_CTRL_SELECT) && !(old & PSP_CTRL_SELECT)) screenshot_results();
		old = pad.Buttons;
		sceDisplayWaitVblankStart();
	}
	gesamp_stop();
	sceGuTerm();
	sceKernelExitGame();
	return 0;
}
