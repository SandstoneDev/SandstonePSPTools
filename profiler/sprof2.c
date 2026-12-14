/*
 * sprof2.c - SandstoneProfiler v2 prototype. See sprof2.h for the API and the rules.
 *
 * Design, and the hardware measurement behind each choice (PROFCAL builds 1-3, PSP-3008, 330 MHz):
 *   - timestamps: sceKernelGetSystemTimeLow, 564 ns per call; a zone costs ~1.17 us hot, ~2.0 us cold.
 *     Zones belong on phases and passes, not on instances.
 *   - events: 12 bytes (start, end, id, depth, kind) in a ring; an 8-byte packing measured no faster.
 *   - thread identity: sceKernelGetThreadId fails in a VTimer handler (0x80020064), so the running
 *     registered thread comes from wait markers: a thread returning from a wait is running, pushes
 *     the thread it preempted and becomes current; a thread about to block pops it back.
 *   - sampler: a VTimer with a period drawn from 0.75..1.25 x the mean (a fixed period aliased by up
 *     to 4.1 points); the handler copies the running thread's shadow stack top and the main zone.
 *     A sample costs 9-11 us of interrupt path plus the cache refill of the interrupted code
 *     (14-27 us in total): ~2.5% of the CPU at 1 kHz.
 *   - shadow stacks: -finstrument-functions hooks push/pop the function address, no timestamp
 *     (49 cycles per call pair for one stack, 98 with the per-thread lookup).
 *   - the clock: the fastest of 40 short windows of a dependent addu chain; a long probe read 148 MHz
 *     with a busy thread around, the windowed one 331.3.
 *   - its own cost: calibrated at init, counted per frame (zones, waits, samples, hook calls, its own
 *     housekeeping, timed), written into the capture; the host subtracts it.
 */
#include "sprof2.h"

#include <pspkernel.h>
#include <pspdisplay.h>
#include <psppower.h>
#include <pspiofilemgr.h>
#include <pspsysmem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>
#include <pspintrman.h>

#define MAX_ZONES     256
#define MAX_COUNTERS  16
#define MAX_THREADS   4
#define ZDEPTH        16
#define SHADOW_MAX    32
#define SAMPLE_FNS    6
#define TRK_NONE      0xFFu
#define VBLANK_US     16683u      /* 59.94 Hz */

#define NO_INSTR __attribute__((no_instrument_function))

/* ------------------------------------------------------------------ records written to the capture */
typedef struct {
	uint32_t t0, t1;
	uint16_t id;
	uint8_t depth;
	uint8_t kind;                   /* 0 zone, 1 wait (id = wait kind) */
} Ev;

typedef struct {
	uint32_t t;                     /* system time, us (VTimer time + its start) */
	uint32_t frame;
	uint8_t slot;                   /* running registered thread, TRK_NONE if none */
	uint8_t flags;                  /* bit 0: that thread was marked waiting; bit 1: main inside a wait */
	uint16_t zone;                  /* innermost open zone of the main thread when slot == 0, else 0xFFFF */
	uint32_t fn[SAMPLE_FNS];        /* shadow stack top first; 0 = none */
} Smp;

typedef struct {
	uint32_t index, t_begin, t_built, t_ge, t_end;
	uint32_t ev_first, ev_count, smp_first, smp_count;
	uint32_t wait_us[SPROF_WAIT_KINDS];
	uint32_t vblanks, prof_us, zones, waits, hook_calls;
	uint32_t run_us[MAX_THREADS];
	uint32_t idle_us;
	int32_t counters[MAX_COUNTERS];
	uint32_t verdict, flags;
	/* capture version 2: memory and Memory Stick counters (sprof2_wrap.c), heap state */
	uint32_t allocs, frees, alloc_bytes, live_blocks, heap_used, max_free;
	uint32_t io_calls, io_bytes, io_us, io_main_us;
	/* capture version 3: the port's GE time, the GE-diagnosis step, free heap bytes */
	uint32_t ge_busy_us, ge_replay_us, gediag, heap_free, reserved;
} Frame;
#define FR_SPIKE     1u          /* flags: this frame froze the recorder */
#define FR_PIPELINED 2u          /* GE done came before the list was built: a CPU/GE pipeline */

/* waits of the registered threads other than main (capture version 2): the host uses them to give back to
 * a thread the samples taken in the scheduler's interrupts-off paths around its waits */
typedef struct {
	uint32_t t0, t1;
	uint8_t slot, kind;
	uint16_t pad;
} TWait;
#define TWAIT_N 2048u

/* ------------------------------------------------------------------ state */
typedef struct {
	volatile uint32_t depth;
	volatile uint32_t fn[SHADOW_MAX];
	uint32_t overflows;
} Shadow;

typedef struct {
	const char *name;
	uint32_t thid, lo, hi;
	volatile uint32_t wait;
	int wait_kind;
	uint32_t wait_t0;
	uint64_t run_prev;
	Shadow sh;
} Slot;

static struct {
	int on, frozen, frame_open;
	sprof_config cfg;
	char dir[192];

	sprof_zone_def *zones[MAX_ZONES];
	uint32_t nzones;
	sprof_counter_def *counters[MAX_COUNTERS];
	uint32_t ncounters;

	Ev *ev;
	uint32_t ev_mask, ev_n;
	Smp *smp;
	uint32_t smp_cap;
	volatile uint32_t smp_n;
	Frame *fr;
	uint32_t fr_mask, fr_n;

	Frame cur;                      /* the open frame */
	uint32_t zt0[ZDEPTH];
	uint16_t zid[ZDEPTH];
	volatile uint32_t zdepth;
	uint32_t vcount0;
	uint64_t idle_prev;
	uint32_t rc_t;                  /* when the run clocks were last read */
	sprof_frame_info last;
	uint32_t hist[32];
	uint32_t nhist;

	Slot slot[MAX_THREADS];
	volatile uint32_t nslots;
	volatile uint32_t cur_slot;
	volatile uint32_t trk_stack[8], trk_sp;

	SceUID vt;
	volatile uint32_t period, rng, vt_start;
	volatile uint32_t hook_calls;

	/* environment and calibration, ns unless noted */
	uint32_t mhz_x100, getter_cpu, getter_bus, fw, total_free, max_free, mem_bytes, init_addr;
	uint32_t c_timer, c_zone, c_inner, c_hook, c_sample, c_wait, c_runclk;
	uint32_t c_zone_best, c_sample_mem;   /* build 3 of PROFV2: the best-of-5 zone, the sample on a memory workload */
	int sampler_paused;
	/* build 5 of PROFV2: thread waits, memory and I/O counters */
	TWait tw[TWAIT_N];
	volatile uint32_t tw_n;
	volatile uint32_t m_allocs, m_frees, m_bytes, m_live, io_calls, io_bytes, io_us, io_main_us;
	volatile int busy;              /* the profiler itself is doing I/O (capture save): counters ignore it */
	uint32_t c0_allocs, c0_frees, c0_bytes, c0_io_calls, c0_io_bytes, c0_io_us, c0_io_main_us;
	/* optional hardware counters (sprof2_hw.c) */
	const sprof__hw_ops *hw;
	/* capture version 3 */
	char scene[48];
	uint32_t save_reason;           /* 0 manual, 1 scene change, 2 shutdown */
	char notes[2048];
	uint32_t notes_len;
	uint32_t heap_free_min, max_free_min;
	const char *const *gd_names;
	uint32_t gd_n, gd_fps, gd_rounds, gd_step, gd_in_step, gd_on;
	void (*gd_apply)(int, void *);
	void *gd_user;
} S;

static NO_INSTR uint32_t now(void) { return sceKernelGetSystemTimeLow(); }

/* ------------------------------------------------------------------ clock probe (windowed) */
#define CHAIN_LOOP(BODY) \
	__asm__ volatile(".set push\n.set noreorder\n" \
	                 "    li $8, 1\n    li $9, 3\n" \
	                 "1:\n" BODY \
	                 "    addiu %0, %0, -1\n" \
	                 "    bnez  %0, 1b\n" \
	                 "    nop\n" \
	                 ".set pop\n" : "+r"(reps) : : "$8", "$9")
#define REPT(n, ins) ".rept " #n "\n" ins "\n.endr\n"
static NO_INSTR __attribute__((noinline)) void chain64(uint32_t reps)  { CHAIN_LOOP(REPT(64, "addu $8, $8, $9")); }
static NO_INSTR __attribute__((noinline)) void chain128(uint32_t reps) { CHAIN_LOOP(REPT(128, "addu $8, $8, $9")); }

static NO_INSTR double clock_windowed(void)
{
	const uint32_t reps = 2500u;
	uint32_t ba = 0xFFFFFFFFu, bb = 0xFFFFFFFFu;
	for (int k = 0; k < 40; k++) {
		uint32_t t0 = now();
		chain64(reps);
		uint32_t a = now() - t0;
		t0 = now();
		chain128(reps);
		uint32_t b = now() - t0;
		if (a < ba) ba = a;
		if (b < bb) bb = b;
	}
	return bb > ba ? (double)reps * 64.0 / (double)(bb - ba) : 0.0;
}

/* ------------------------------------------------------------------ thread tracker */
static NO_INSTR int my_slot(void)
{
	uint32_t thid = (uint32_t)sceKernelGetThreadId();
	for (uint32_t i = 0; i < S.nslots; i++)
		if (S.slot[i].thid == thid) return (int)i;
	return -1;
}

int sprof_thread_register(const char *name)
{
	if (!S.on || S.nslots >= MAX_THREADS) return -1;
	SceKernelThreadInfo info;
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	if (sceKernelReferThreadStatus(sceKernelGetThreadId(), &info) < 0) return -1;
	uint32_t i = S.nslots;
	Slot *s = &S.slot[i];
	memset(s, 0, sizeof *s);
	s->name = name;
	s->thid = (uint32_t)sceKernelGetThreadId();
	s->lo = (uint32_t)info.stack;
	s->hi = (uint32_t)info.stack + (uint32_t)info.stackSize;
	SceKernelThreadRunStatus rs;    /* run clock baseline: a thread registered late starts from now, not from 0 */
	memset(&rs, 0, sizeof rs);
	rs.size = sizeof rs;
	if (sceKernelReferThreadRunStatus((SceUID)s->thid, &rs) >= 0)
		s->run_prev = ((uint64_t)rs.runClocks.hi << 32) | rs.runClocks.low;
	S.nslots = i + 1;
	/* it runs now: whatever registered thread was current got preempted */
	uint32_t c = S.cur_slot;
	if (c != i && c != TRK_NONE && !S.slot[c].wait && S.trk_sp < 8) S.trk_stack[S.trk_sp++] = c;
	S.cur_slot = i;
	return (int)i;
}

void sprof_wait_begin(int kind)
{
	if (!S.on) return;
	int i = my_slot();
	if (i < 0) return;
	Slot *s = &S.slot[i];
	s->wait_kind = kind;
	s->wait_t0 = now();
	s->wait = 1;
	if (S.cur_slot == (uint32_t)i) S.cur_slot = S.trk_sp ? S.trk_stack[--S.trk_sp] : TRK_NONE;
}

void sprof_wait_end(void)
{
	if (!S.on) return;
	int i = my_slot();
	if (i < 0) return;
	Slot *s = &S.slot[i];
	uint32_t t = now();
	s->wait = 0;
	uint32_t c = S.cur_slot;
	if (c != (uint32_t)i) {
		if (c != TRK_NONE && !S.slot[c].wait && S.trk_sp < 8) S.trk_stack[S.trk_sp++] = c;
		S.cur_slot = (uint32_t)i;
	}
	if (i != 0 && !S.frozen) {     /* another registered thread: its own small ring, interrupts off */
		int intr = sceKernelCpuSuspendIntr();
		TWait *w = &S.tw[S.tw_n++ & (TWAIT_N - 1)];
		w->t0 = s->wait_t0;
		w->t1 = t;
		w->slot = (uint8_t)i;
		w->kind = (uint8_t)s->wait_kind;
		sceKernelCpuResumeIntr(intr);
	}
	if (i == 0 && S.frame_open && s->wait_kind >= 0 && s->wait_kind < SPROF_WAIT_KINDS) {
		S.cur.wait_us[s->wait_kind] += t - s->wait_t0;
		S.cur.waits++;
		if (!S.frozen) {
			Ev *e = &S.ev[S.ev_n++ & S.ev_mask];
			e->t0 = s->wait_t0;
			e->t1 = t;
			e->id = (uint16_t)s->wait_kind;
			e->depth = (uint8_t)S.zdepth;
			e->kind = 1;
		}
	}
}

/* ------------------------------------------------------------------ memory and I/O counters */
/* Called by sprof2_wrap.c (linker wraps). Plain counters: on one core a preemption between the load and the
 * store of an increment can lose one count; the I/O time per thread is exact. */
void sprof__note_alloc(uint32_t bytes)
{
	if (!S.on || S.busy) return;
	S.m_allocs++;
	S.m_bytes += bytes;
	S.m_live++;
}

void sprof__note_free(void)
{
	if (!S.on || S.busy) return;
	S.m_frees++;
	if (S.m_live) S.m_live--;
}

int sprof__io_begin(void)
{
	if (!S.on || S.busy) return 0;
	sprof_wait_begin(SPROF_WAIT_IO);
	return 1;
}

void sprof__io_end(int marked, uint32_t bytes, uint32_t us)
{
	if (!marked) return;
	S.io_calls++;
	S.io_bytes += bytes;
	S.io_us += us;
	if (my_slot() == 0) S.io_main_us += us;
	sprof_wait_end();
}

/* ------------------------------------------------------------------ shadow-stack hooks */
void __cyg_profile_func_enter(void *fn, void *site) NO_INSTR;
void __cyg_profile_func_exit(void *fn, void *site) NO_INSTR;

static inline __attribute__((always_inline)) Shadow *my_shadow(void)
{
	uint32_t sp;
	__asm__ volatile("move %0, $sp" : "=r"(sp));
	uint32_t c = S.cur_slot;
	if (c < MAX_THREADS && sp - S.slot[c].lo < S.slot[c].hi - S.slot[c].lo) return &S.slot[c].sh;
	for (uint32_t i = 0; i < S.nslots; i++)
		if (sp - S.slot[i].lo < S.slot[i].hi - S.slot[i].lo) return &S.slot[i].sh;
	return 0;
}

void __cyg_profile_func_enter(void *fn, void *site)
{
	(void)site;
	Shadow *s = my_shadow();
	if (!s) return;
	uint32_t d = s->depth;
	if (d < SHADOW_MAX) s->fn[d] = (uint32_t)fn;
	else s->overflows++;
	s->depth = d + 1;
	S.hook_calls++;
}

void __cyg_profile_func_exit(void *fn, void *site)
{
	(void)fn; (void)site;
	Shadow *s = my_shadow();
	if (s && s->depth) s->depth--;
}

/* ------------------------------------------------------------------ sampler */
static NO_INSTR SceUInt vt_handler(SceUID uid, SceKernelSysClock *sched, SceKernelSysClock *curc, void *common)
{
	(void)uid; (void)sched; (void)common;
	uint32_t n = S.smp_n;
	if (!S.frozen && S.smp && n < 0xFFFFFFFFu) {
		Smp *p = &S.smp[n % S.smp_cap];
		uint32_t c = S.cur_slot;
		p->t = S.vt_start + curc->low;
		p->frame = S.cur.index;
		p->slot = (uint8_t)c;
		p->flags = (uint8_t)((c < MAX_THREADS && S.slot[c].wait ? 1 : 0) | (S.slot[0].wait ? 2 : 0));
		p->zone = (c == 0 && S.zdepth && S.zdepth <= ZDEPTH) ? S.zid[S.zdepth - 1] : 0xFFFF;
		const Shadow *sh = c < MAX_THREADS ? &S.slot[c].sh : 0;
		uint32_t d = sh ? sh->depth : 0;
		if (d > SHADOW_MAX) d = SHADOW_MAX;
		for (uint32_t k = 0; k < SAMPLE_FNS; k++) p->fn[k] = k < d ? sh->fn[d - 1 - k] : 0;
		S.smp_n = n + 1;
	}
	uint32_t x = S.rng;
	x ^= x << 13; x ^= x >> 17; x ^= x << 5;
	S.rng = x;
	uint32_t p = S.period;
	return p - p / 4 + x % (p / 2 + 1);
}

static NO_INSTR void sampler_start(uint32_t hz)
{
	if (!hz) return;
	S.period = 1000000u / hz;
	S.rng = 0x9E3779B9u;
	S.vt = sceKernelCreateVTimer("sprof2_sampler", NULL);
	if (S.vt < 0) return;
	SceKernelSysClock first = { S.period, 0 };
	S.vt_start = now();
	if (sceKernelSetVTimerHandler(S.vt, &first, vt_handler, NULL) < 0 || sceKernelStartVTimer(S.vt) < 0) {
		sceKernelDeleteVTimer(S.vt);
		S.vt = -1;
	}
}

static NO_INSTR void sampler_stop(void)
{
	if (S.vt < 0) return;
	sceKernelStopVTimer(S.vt);
	sceKernelCancelVTimerHandler(S.vt);
	sceKernelDeleteVTimer(S.vt);
	S.vt = -1;
}

/* ------------------------------------------------------------------ zones and counters */
static NO_INSTR void zone_register(sprof_zone_def *z)
{
	if (S.nzones >= MAX_ZONES) { z->id = 0xFFFE; return; }
	S.zones[S.nzones] = z;
	z->id = (uint16_t)S.nzones++;
}

void sprof_zone_begin(sprof_zone_def *z)
{
	if (!S.on) return;
	if (z->id == 0xFFFF) zone_register(z);
	uint32_t d = S.zdepth;
	if (d < ZDEPTH) {
		S.zid[d] = z->id;
		if (S.hw && S.hw->zone_begin) S.hw->zone_begin(d);
		S.zt0[d] = now();
	}
	S.zdepth = d + 1;
}

void sprof_zone_end(void)
{
	if (!S.on || !S.zdepth) return;
	uint32_t t = now();
	uint32_t d = --S.zdepth;
	if (d >= ZDEPTH) return;
	S.cur.zones++;
	if (S.frozen || S.zid[d] >= MAX_ZONES) {
		if (S.hw && S.hw->zone_end) S.hw->zone_end(d, 0, 0);
		return;
	}
	uint32_t at = S.ev_n++;
	Ev *e = &S.ev[at & S.ev_mask];
	e->t0 = S.zt0[d];
	e->t1 = t;
	e->id = S.zid[d];
	e->depth = (uint8_t)d;
	e->kind = 0;
	if (S.hw && S.hw->zone_end) S.hw->zone_end(d, at, 1);
}

void sprof_count(sprof_counter_def *c, int32_t v)
{
	if (!S.on) return;
	if (c->id == 0xFFFF) {
		if (S.ncounters >= MAX_COUNTERS) { c->id = 0xFFFE; return; }
		S.counters[S.ncounters] = c;
		c->id = (uint16_t)S.ncounters++;
	}
	if (c->id >= MAX_COUNTERS) return;
	int32_t *x = &S.cur.counters[c->id];
	if (c->kind == SPROF_SUM) *x += v;
	else if (c->kind == SPROF_LAST) *x = v;
	else if (v > *x) *x = v;
}

/* ------------------------------------------------------------------ frames */
static NO_INSTR uint64_t clk64(const SceKernelSysClock *c) { return ((uint64_t)c->hi << 32) | c->low; }

/* Run clocks of the registered threads and of the idle thread since the last reading, into f (0 = only take a
 * new baseline). Read at frame end; a frame that begins more than RC_GAP_US after the last reading takes a new
 * baseline first, so its numbers do not carry the stretch without frames before it (an A/B off block, a load,
 * a capture save): PROFV2 b5 had 13 s of idle in the first frame of a capture. */
#define RC_GAP_US 2000u
static NO_INSTR void run_clocks_read(Frame *f)
{
	for (uint32_t i = 0; i < S.nslots; i++) {
		SceKernelThreadRunStatus rs;
		memset(&rs, 0, sizeof rs);
		rs.size = sizeof rs;
		if (sceKernelReferThreadRunStatus((SceUID)S.slot[i].thid, &rs) >= 0) {
			uint64_t r = clk64(&rs.runClocks);
			if (f) f->run_us[i] = (uint32_t)(r - S.slot[i].run_prev);
			S.slot[i].run_prev = r;
		}
	}
	SceKernelSystemStatus st;
	memset(&st, 0, sizeof st);
	st.size = sizeof st;
	if (sceKernelReferSystemStatus(&st) >= 0) {
		uint64_t idle = clk64(&st.idleClocks);
		if (f) f->idle_us = (uint32_t)(idle - S.idle_prev);
		S.idle_prev = idle;
	}
	S.rc_t = now();
}

void sprof_frame_begin(void)
{
	if (!S.on || S.frame_open) return;
	uint32_t h0 = now();
	if (S.cfg.run_clocks && h0 - S.rc_t > RC_GAP_US) run_clocks_read(0);
	uint32_t keep_idx = S.cur.index;
	int32_t keep[MAX_COUNTERS];
	memcpy(keep, S.cur.counters, sizeof keep);
	memset(&S.cur, 0, sizeof S.cur);
	S.cur.index = keep_idx;
	for (uint32_t i = 0; i < S.ncounters; i++)
		if (S.counters[i]->kind == SPROF_LAST) S.cur.counters[i] = keep[i];
	S.cur.ev_first = S.ev_n;
	S.cur.smp_first = S.smp_n;
	S.cur.hook_calls = S.hook_calls;
	S.c0_allocs = S.m_allocs; S.c0_frees = S.m_frees; S.c0_bytes = S.m_bytes;
	S.c0_io_calls = S.io_calls; S.c0_io_bytes = S.io_bytes; S.c0_io_us = S.io_us; S.c0_io_main_us = S.io_main_us;
	S.vcount0 = sceDisplayGetVcount();
	S.zdepth = 0;
	if (S.gd_on) {
		uint32_t step = S.gd_step;               /* even: baseline; odd: toggle (step / 2) % n */
		int flag = (step & 1u) ? (int)((step / 2u) % S.gd_n) : -1;
		if (S.gd_in_step == 0 && S.gd_apply) S.gd_apply(flag, S.gd_user);
		S.cur.gediag = (flag < 0 ? 1u : 2u + (uint32_t)flag) | (S.gd_in_step < 255u ? S.gd_in_step : 255u) << 8 |
		               (step / (2u * S.gd_n)) << 16;
	}
	S.frame_open = 1;
	if (S.hw && S.hw->frame_begin) S.hw->frame_begin();
	S.cur.t_begin = now();
	S.cur.prof_us = S.cur.t_begin - h0;
}

void sprof_list_built(void) { if (S.on && S.frame_open && !S.cur.t_built) S.cur.t_built = now(); }
void sprof_ge_done(void) { if (S.on && S.frame_open && !S.cur.t_ge) S.cur.t_ge = now(); }

static NO_INSTR int verdict(const Frame *f, uint32_t frame_us, uint32_t active)
{
	uint32_t io = f->wait_us[SPROF_WAIT_IO], ge = f->wait_us[SPROF_WAIT_GE], vb = f->wait_us[SPROF_WAIT_VBLANK];
	if (io * 5 > frame_us) return SPROF_VERDICT_IO;
	if (frame_us <= VBLANK_US + VBLANK_US / 20) return vb > 500 ? SPROF_VERDICT_PRESENT : SPROF_VERDICT_BALANCED;
	if (f->ge_busy_us) {
		/* the GE time is known: whichever of CPU work and GE busy is longer bounds the frame (with a CPU/GE
		   pipeline the GE wait alone says little) */
		int32_t cpu = (int32_t)frame_us - (int32_t)ge - (int32_t)vb;
		return (int32_t)f->ge_busy_us > cpu ? SPROF_VERDICT_GE : SPROF_VERDICT_CPU;
	}
	if (ge * 5 > frame_us) return SPROF_VERDICT_GE;
	(void)active;
	return SPROF_VERDICT_CPU;
}

static NO_INSTR uint32_t median_hist(uint32_t v)
{
	S.hist[S.nhist++ & 31] = v;
	uint32_t n = S.nhist < 32 ? S.nhist : 32, a[32];
	memcpy(a, S.hist, n * sizeof *a);
	for (uint32_t i = 1; i < n; i++) {
		uint32_t x = a[i], j = i;
		while (j && a[j - 1] > x) { a[j] = a[j - 1]; j--; }
		a[j] = x;
	}
	return a[n / 2];
}

void sprof_frame_end(void)
{
	if (!S.on || !S.frame_open) return;
	uint32_t t_end = now();
	Frame *f = &S.cur;
	f->t_end = t_end;
	if (!f->t_built) f->t_built = t_end;
	if (!f->t_ge) f->t_ge = f->t_built;
	if ((int32_t)(f->t_ge - f->t_built) < 0) f->flags |= FR_PIPELINED;   /* GE done before the list: pipeline */
	f->vblanks = sceDisplayGetVcount() - S.vcount0;
	f->ev_count = S.ev_n - f->ev_first;
	f->smp_count = S.smp_n - f->smp_first;
	f->hook_calls = S.hook_calls - f->hook_calls;
	f->allocs = S.m_allocs - S.c0_allocs;
	f->frees = S.m_frees - S.c0_frees;
	f->alloc_bytes = S.m_bytes - S.c0_bytes;
	f->live_blocks = S.m_live;
	f->io_calls = S.io_calls - S.c0_io_calls;
	f->io_bytes = S.io_bytes - S.c0_io_bytes;
	f->io_us = S.io_us - S.c0_io_us;
	f->io_main_us = S.io_main_us - S.c0_io_main_us;
	if (S.cfg.heap_stats) {
		struct mallinfo mi = mallinfo();
		f->heap_used = (uint32_t)mi.uordblks;
		f->heap_free = (uint32_t)mi.fordblks;
		f->max_free = (uint32_t)sceKernelMaxFreeMemSize();
		if (f->heap_free < S.heap_free_min) S.heap_free_min = f->heap_free;
		if (f->max_free < S.max_free_min) S.max_free_min = f->max_free;
	}
	if (S.cfg.run_clocks) run_clocks_read(f);
	uint32_t frame_us = t_end - f->t_begin, waits = 0;
	for (int k = 0; k < SPROF_WAIT_KINDS; k++) waits += f->wait_us[k];
	uint32_t active = frame_us > waits ? frame_us - waits : 0;
	f->verdict = (uint32_t)verdict(f, frame_us, active);

	sprof_frame_info *L = &S.last;
	L->index = f->index;
	L->frame_us = frame_us;
	L->build_us = f->t_built - f->t_begin;
	L->ge_tail_us = (f->flags & FR_PIPELINED) ? 0 : f->t_ge - f->t_built;   /* never an unsigned underflow */
	L->present_us = t_end - f->t_ge;
	memcpy(L->wait_us, f->wait_us, sizeof L->wait_us);
	L->cpu_active_us = active;
	L->vblanks = f->vblanks;
	L->verdict = (int)f->verdict;

	/* the profiler's own cost in this frame, from the calibration (ns) plus its timed housekeeping */
	/* Only samples that interrupted a running registered thread add to the frame's work. A sample taken while
	 * every registered thread was blocked (GE sync, vblank) costs idle time: PROFV2 b3 on a PSP-3008 counted all
	 * 33 samples per frame and over-estimated the A/B cost by 46% (420 vs 287 us); with the 20 on-CPU samples
	 * the same calibration gives 275 us. */
	uint32_t on_cpu = 0;
	if (S.smp)
		for (uint32_t i = f->smp_first; i != S.smp_n; i++) {
			const Smp *p = &S.smp[i % S.smp_cap];
			if (p->slot < MAX_THREADS && !(p->flags & 1)) on_cpu++;
		}
	uint32_t est = f->zones * S.c_zone + f->waits * S.c_wait + on_cpu * S.c_sample +
	               f->hook_calls * S.c_hook + (S.cfg.run_clocks ? (S.nslots + 1) * S.c_runclk : 0);
	uint32_t extra = S.c_sample_mem > S.c_sample ? on_cpu * (S.c_sample_mem - S.c_sample) : 0;
	L->samples_on_cpu = on_cpu;
	L->allocs = f->allocs; L->frees = f->frees; L->alloc_bytes = f->alloc_bytes;
	L->io_calls = f->io_calls; L->io_bytes = f->io_bytes; L->io_us = f->io_us;
	L->samples = f->smp_count;

	uint32_t med = median_hist(frame_us);
	if (S.hw && S.hw->frame_end) est += S.hw->frame_end(S.fr_n, f->zones, !S.frozen);
	f->prof_us += est / 1000u;
	if (!S.frozen) {
		S.fr[S.fr_n++ & S.fr_mask] = *f;
		if (S.cfg.spike_x10 && S.nhist >= 32 && (uint64_t)frame_us * 10u > (uint64_t)med * S.cfg.spike_x10) {
			S.frozen = 1;
			S.fr[(S.fr_n - 1) & S.fr_mask].flags |= FR_SPIKE;   /* the spike that froze the recorder */
		}
	}
	S.frame_open = 0;
	f->index++;
	uint32_t house = now() - t_end;
	L->prof_us = f->prof_us + house;
	L->prof_hi_us = L->prof_us + extra / 1000u;
	if (!S.frozen) S.fr[(S.fr_n - 1) & S.fr_mask].prof_us += house;
	if (S.gd_on && ++S.gd_in_step >= S.gd_fps) {
		S.gd_in_step = 0;
		if (++S.gd_step >= S.gd_rounds * 2u * S.gd_n) {
			S.gd_on = 0;
			if (S.gd_apply) S.gd_apply(-1, S.gd_user);   /* normal rendering again */
		}
	}
}

const sprof_frame_info *sprof_last_frame(void) { return &S.last; }

const char *sprof_verdict_name(int v)
{
	static const char *const n[] = { "balanced", "CPU", "GE", "present", "IO" };
	return v >= 0 && v <= 4 ? n[v] : "?";
}

void sprof_freeze(void) { S.frozen = 1; }

int sprof_is_frozen(void) { return S.on && S.frozen; }

void sprof_sampler_pause(int paused)
{
	if (!S.on || !S.cfg.sampler_hz || paused == S.sampler_paused) return;
	S.sampler_paused = paused;
	if (paused) sampler_stop();
	else sampler_start(S.cfg.sampler_hz);
}

/* ------------------------------------------------------------------ init: calibration */
static NO_INSTR __attribute__((noinline)) void work_unit(int mem)
{
	if (!mem) { chain128(1500); return; }
	volatile uint32_t *w = (volatile uint32_t *)S.ev;   /* the empty event ring as scratch: 12 KB */
	uint32_t acc = 1;
	for (int pass = 0; pass < 16; pass++)
		for (int i = 0; i < 3072; i++) { acc += w[i]; w[i] = acc; }
}

static NO_INSTR uint32_t sample_cost(int mem)
{
	uint32_t off = 0xFFFFFFFFu, t0;
	for (int r = 0; r < 3; r++) {
		t0 = now();
		for (int k = 0; k < 30; k++) work_unit(mem);
		uint32_t t = now() - t0;
		if (t < off) off = t;
	}
	/* the median of three timed runs: one run moved between 11.2 and 14.2 us on the same kind of console */
	uint32_t c[3];
	for (int r = 0; r < 3; r++) {
		uint32_t s0 = S.smp_n, f0 = S.frozen;
		S.frozen = 0;
		sampler_start(4000);
		t0 = now();
		for (int k = 0; k < 30; k++) work_unit(mem);
		uint32_t on = now() - t0;
		sampler_stop();
		uint32_t cnt = S.smp_n - s0;
		S.smp_n = s0;                /* the calibration samples are not part of any frame */
		S.frozen = f0;
		c[r] = (!cnt || on <= off) ? 0 : (on - off) * 1000u / cnt;
	}
	uint32_t a = c[0], b = c[1], d = c[2];
	return a > b ? (b > d ? b : (a > d ? d : a)) : (a > d ? a : (b > d ? d : b));
}
static NO_INSTR void calibrate(void)
{
	uint32_t t0, best;
	/* the timer */
	t0 = now();
	for (int i = 0; i < 1000; i++) (void)now();
	S.c_timer = (now() - t0);        /* us per 1000 calls = ns per call */

	/* a zone: 10 runs of 400 empty zones and of 400 empty loops; the estimate uses the median of the run
	 * means (an average cost, as compensation needs; PROFV2 b2 showed a best-of-5 moving 1450 -> 1970 ns
	 * between builds). The best run is kept for reference. Recorded durations give the part of a zone's own
	 * cost that falls inside its window. */
	static sprof_zone_def zc = { "sprof2.calibration", __FILE__, __LINE__, 0xFFFF };
	uint32_t ev0 = S.ev_n, zr[10], bz = 0xFFFFFFFFu, bl = 0xFFFFFFFFu;
	for (int r = 0; r < 10; r++) {
		t0 = now();
		for (int i = 0; i < 400; i++) { sprof_zone_begin(&zc); __asm__ volatile(""); sprof_zone_end(); }
		uint32_t tz = now() - t0;
		t0 = now();
		for (int i = 0; i < 400; i++) __asm__ volatile("");
		uint32_t tl = now() - t0;
		zr[r] = tz > tl ? tz - tl : 0;
		if (tz < bz) bz = tz;
		if (tl < bl) bl = tl;
	}
	for (int i = 1; i < 10; i++) { uint32_t x = zr[i]; int j = i; while (j && zr[j - 1] > x) { zr[j] = zr[j - 1]; j--; } zr[j] = x; }
	S.c_zone = (zr[4] + zr[5]) * 1000u / 2u / 400u;
	S.c_zone_best = bz > bl ? (bz - bl) * 1000u / 400u : 0;
	uint64_t sum = 0;
	uint32_t n = S.ev_n - ev0;
	for (uint32_t i = 0; i < n; i++) { const Ev *e = &S.ev[(ev0 + i) & S.ev_mask]; sum += e->t1 - e->t0; }
	S.c_inner = n ? (uint32_t)(sum * 1000u / n) : 0;
	S.ev_n = ev0;                    /* the calibration zones are not part of any frame */

	/* a hook pair, called directly (the call-site setup of an instrumented call adds a few cycles) */
	best = 0xFFFFFFFFu;
	for (int r = 0; r < 5; r++) {
		t0 = now();
		for (int i = 0; i < 2000; i++) { __cyg_profile_func_enter((void *)calibrate, 0); __cyg_profile_func_exit((void *)calibrate, 0); }
		uint32_t t = now() - t0;
		if (t < best) best = t;
	}
	S.c_hook = best * 1000u / 2000u;
	S.hook_calls = 0;

	/* a wait pair (thread lookup + two timer reads), measured on a zero-length wait */
	int was_open = S.frame_open;
	S.frame_open = 0;
	t0 = now();
	for (int i = 0; i < 200; i++) { sprof_wait_begin(SPROF_WAIT_OTHER); sprof_wait_end(); }
	S.c_wait = (now() - t0) * 1000u / 200u;
	S.frame_open = was_open;

	/* run clocks */
	SceKernelThreadRunStatus rs;
	t0 = now();
	for (int i = 0; i < 100; i++) { memset(&rs, 0, sizeof rs); rs.size = sizeof rs; sceKernelReferThreadRunStatus(sceKernelGetThreadId(), &rs); }
	S.c_runclk = (now() - t0) * 1000u / 100u;

	/* a sample: the real handler at 4 kHz, on two workloads. Register-only (a dependent addu chain): the
	 * interrupt path, the floor. Memory: a 12 KB working set read and written in the D-cache, which every
	 * interrupt partly evicts: the cost a real frame pays (PROFCAL: 9-11 us register-only, 14-27 us mixed). */
	if (S.cfg.sampler_hz) {
		S.c_sample = sample_cost(0);
		S.c_sample_mem = sample_cost(1);
	}
}

void sprof_default_config(sprof_config *c)
{
	memset(c, 0, sizeof *c);
	c->event_kb = 512;
	c->sample_kb = 256;
	c->frames = 1024;
	c->sampler_hz = 0;
	c->run_clocks = 1;
	c->spike_x10 = 0;
	c->heap_stats = 1;
	c->scene_min_frames = 30;
	c->save_on_shutdown = 1;
	c->run_header_battery = 0;
}

static NO_INSTR uint32_t pow2_floor(uint32_t v)
{
	uint32_t p = 1;
	while (p * 2 <= v) p *= 2;
	return p;
}

int sprof_init(const sprof_config *c)
{
	if (S.on) return -1;
	memset(&S, 0, sizeof S);
	S.cfg = *c;
	if (c->capture_dir) snprintf(S.dir, sizeof S.dir, "%s", c->capture_dir);
	uint32_t evn = pow2_floor((c->event_kb ? c->event_kb : 512) * 1024u / sizeof(Ev));
	uint32_t frn = pow2_floor(c->frames ? c->frames : 1024);
	S.smp_cap = (c->sample_kb ? c->sample_kb : 256) * 1024u / sizeof(Smp);
	S.ev = (Ev *)malloc(evn * sizeof(Ev));
	S.fr = (Frame *)malloc(frn * sizeof(Frame));
	S.smp = c->sampler_hz ? (Smp *)malloc(S.smp_cap * sizeof(Smp)) : 0;
	if (!S.ev || !S.fr || (c->sampler_hz && !S.smp)) { free(S.ev); free(S.fr); free(S.smp); memset(&S, 0, sizeof S); return -2; }
	S.ev_mask = evn - 1;
	S.fr_mask = frn - 1;
	S.mem_bytes = evn * sizeof(Ev) + frn * sizeof(Frame) + (S.smp ? S.smp_cap * sizeof(Smp) : 0);
	S.vt = -1;
	S.cur_slot = TRK_NONE;
	S.heap_free_min = S.max_free_min = 0xFFFFFFFFu;
	if (!S.cfg.scene_min_frames) S.cfg.scene_min_frames = 30;
	S.on = 1;
	sprof_thread_register("main");

	S.mhz_x100 = (uint32_t)(clock_windowed() * 100.0);
	S.getter_cpu = (uint32_t)scePowerGetCpuClockFrequencyInt();
	S.getter_bus = (uint32_t)scePowerGetBusClockFrequencyInt();
	S.fw = (uint32_t)sceKernelDevkitVersion();
	S.total_free = (uint32_t)sceKernelTotalFreeMemSize();
	S.max_free = (uint32_t)sceKernelMaxFreeMemSize();
	S.init_addr = (uint32_t)(uintptr_t)&sprof_init;
	calibrate();

	SceKernelSystemStatus st;
	memset(&st, 0, sizeof st);
	st.size = sizeof st;
	if (sceKernelReferSystemStatus(&st) >= 0) S.idle_prev = clk64(&st.idleClocks);
	S.rc_t = now();
	sampler_start(c->sampler_hz);
	return 0;
}

void sprof_shutdown(void)
{
	if (!S.on) return;
	if (S.cfg.save_on_shutdown && !S.frame_open && S.fr_n >= S.cfg.scene_min_frames && S.dir[0]) {
		S.save_reason = 2;
		sprof_capture_save();
	}
	if (S.gd_on && S.gd_apply) S.gd_apply(-1, S.gd_user);
	S.gd_on = 0;
	if (S.hw && S.hw->shutdown) S.hw->shutdown();
	S.hw = 0;
	sampler_stop();
	S.on = 0;
	free(S.ev);
	free(S.fr);
	free(S.smp);
	S.ev = 0; S.fr = 0; S.smp = 0;
}

/* ------------------------------------------------------------------ capture file */
static NO_INSTR int put(SceUID fd, const void *p, uint32_t n) { return sceIoWrite(fd, p, n) == (int)n; }

static NO_INSTR int chunk(SceUID fd, const char tag[4], const void *p, uint32_t n)
{
	return put(fd, tag, 4) && put(fd, &n, 4) && (!n || put(fd, p, n));
}

static NO_INSTR int put_str(uint8_t *b, uint32_t *o, uint32_t cap, const char *s)
{
	uint32_t n = s ? (uint32_t)strlen(s) : 0;
	if (n > 255) n = 255;
	if (*o + 1 + n > cap) return 0;
	b[(*o)++] = (uint8_t)n;
	memcpy(b + *o, s, n);
	*o += n;
	return 1;
}

static NO_INSTR int next_file_number(void)
{
	SceIoDirent e;
	int next = 0;
	SceUID d = sceIoDopen(S.dir);
	if (d < 0) return 0;
	for (;;) {
		memset(&e, 0, sizeof e);
		if (sceIoDread(d, &e) <= 0) break;
		const char *n = e.d_name;
		if (strlen(n) == 11 && !strncasecmp(n, "prof", 4) && !strcasecmp(n + 7, ".spr") &&
		    n[4] >= '0' && n[4] <= '9' && n[5] >= '0' && n[5] <= '9' && n[6] >= '0' && n[6] <= '9') {
			int v = (n[4] - '0') * 100 + (n[5] - '0') * 10 + (n[6] - '0');
			if (v >= next) next = v + 1;
		}
	}
	sceIoDclose(d);
	return next;
}

int sprof_capture_save(void)
{
	if (!S.on || S.frame_open || !S.dir[0]) return -1;
	int was_frozen = S.frozen;
	S.busy = 1;                      /* the wrapped I/O below is the profiler's own */
	S.frozen = 1;                    /* the sampler stops writing while we read */

	/* the valid window: frames whose events and samples are all still in the rings */
	uint32_t evcap = S.ev_mask + 1, frcap = S.fr_mask + 1;
	uint32_t f_last = S.fr_n, f_first = S.fr_n > frcap ? S.fr_n - frcap : 0;
	while (f_first < f_last) {
		const Frame *f = &S.fr[f_first & S.fr_mask];
		if (S.ev_n - f->ev_first <= evcap && (!S.smp || S.smp_n - f->smp_first <= S.smp_cap)) break;
		f_first++;
	}
	uint32_t nf = f_last - f_first;
	uint32_t ev0 = nf ? S.fr[f_first & S.fr_mask].ev_first : S.ev_n;
	uint32_t ev1 = nf ? S.fr[(f_last - 1) & S.fr_mask].ev_first + S.fr[(f_last - 1) & S.fr_mask].ev_count : S.ev_n;
	uint32_t sm0 = nf ? S.fr[f_first & S.fr_mask].smp_first : S.smp_n;
	uint32_t sm1 = nf ? S.fr[(f_last - 1) & S.fr_mask].smp_first + S.fr[(f_last - 1) & S.fr_mask].smp_count : S.smp_n;

	/* the next free number: one listing for the start, then sceIoGetstat to step over any name the listing
	 * missed (case, a file written meanwhile); never overwrite */
	int num = next_file_number();
	char path[256];
	SceUID fd = -1;
	for (; num < 1000; num++) {
		SceIoStat st;
		snprintf(path, sizeof path, "%s/prof%03d.spr", S.dir, num);
		if (sceIoGetstat(path, &st) >= 0) continue;
		fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL, 0666);
		break;
	}
	if (fd < 0) { S.frozen = was_frozen; S.busy = 0; return fd < 0 ? fd : -1; }

	uint32_t hdr[4] = { 0x32525053u /* "SPR2" */, 3, S.cfg.build, 0 };
	int ok = put(fd, hdr, sizeof hdr);
	uint32_t env[12] = { S.mhz_x100, S.getter_cpu, S.getter_bus, S.fw, S.total_free, S.max_free, S.mem_bytes,
	                     S.cfg.sampler_hz, S.init_addr, S.nslots, nf, S.cfg.run_clocks };
	ok = ok && chunk(fd, "ENVI", env, sizeof env);
	{
		/* run header (version 3; the clocks are in ENVI): the lowest free heap and largest free block so far, the battery only if
		   asked (personal data) */
		uint32_t rh[8] = { 0 /* reserved */, S.heap_free_min, S.max_free_min,
		                   0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, S.save_reason, 0 };
		if (S.cfg.run_header_battery) {
			rh[3] = (uint32_t)scePowerGetBatteryLifePercent();
			rh[4] = (uint32_t)scePowerGetBatteryVolt();
			rh[5] = (uint32_t)scePowerIsPowerOnline();
		}
		ok = ok && chunk(fd, "RUNH", rh, sizeof rh);
		ok = ok && chunk(fd, "SCEN", S.scene, (uint32_t)strlen(S.scene));
		if (S.notes_len) ok = ok && chunk(fd, "NOTE", S.notes, S.notes_len);
	}
	uint32_t cal[10] = { S.c_timer, S.c_zone, S.c_inner, S.c_hook, S.c_sample, S.c_wait, S.c_runclk, S.c_zone_best,
	                     S.c_sample_mem, 1 /* estimator: 1 = prof_us counts on-CPU samples only */ };
	ok = ok && chunk(fd, "CALB", cal, sizeof cal);

	static uint8_t names[16384];
	uint32_t o = 0;
	memcpy(names + o, &S.nzones, 4); o += 4;
	for (uint32_t i = 0; i < S.nzones && ok; i++) {
		uint32_t line = (uint32_t)S.zones[i]->line;
		memcpy(names + o, &line, 4); o += 4;
		ok = put_str(names, &o, sizeof names, S.zones[i]->name) && put_str(names, &o, sizeof names, S.zones[i]->file);
		if (o + 8 > sizeof names) break;
	}
	ok = ok && chunk(fd, "ZONE", names, o);
	o = 0;
	memcpy(names + o, &S.ncounters, 4); o += 4;
	for (uint32_t i = 0; i < S.ncounters && ok; i++) {
		names[o++] = (uint8_t)S.counters[i]->kind;
		ok = put_str(names, &o, sizeof names, S.counters[i]->name);
	}
	ok = ok && chunk(fd, "CNTR", names, o);
	o = 0;
	uint32_t nslots = S.nslots;
	memcpy(names + o, &nslots, 4); o += 4;
	for (uint32_t i = 0; i < nslots && ok; i++) {
		memcpy(names + o, &S.slot[i].thid, 4); o += 4;
		ok = put_str(names, &o, sizeof names, S.slot[i].name);
	}
	ok = ok && chunk(fd, "THRD", names, o);
	if (S.gd_names && S.gd_n) {
		o = 0;
		uint32_t gh[3] = { S.gd_n, S.gd_fps, S.gd_rounds };
		memcpy(names + o, gh, sizeof gh); o += sizeof gh;
		for (uint32_t i = 0; i < S.gd_n && ok; i++) ok = put_str(names, &o, sizeof names, S.gd_names[i]);
		ok = ok && chunk(fd, "GDIA", names, o);
	}

	/* frames, rebased so that ev_first / smp_first index the chunks below */
	uint32_t fbytes = nf * sizeof(Frame);
	ok = ok && put(fd, "FRAM", 4) && put(fd, &fbytes, 4);
	for (uint32_t i = f_first; i < f_last && ok; i++) {
		Frame f = S.fr[i & S.fr_mask];
		f.ev_first -= ev0;
		f.smp_first -= sm0;
		ok = put(fd, &f, sizeof f);
	}
	uint32_t ebytes = (ev1 - ev0) * sizeof(Ev);
	ok = ok && put(fd, "EVNT", 4) && put(fd, &ebytes, 4);
	for (uint32_t i = ev0; i < ev1 && ok; ) {      /* the ring in at most two pieces */
		uint32_t at = i & S.ev_mask, n = ev1 - i;
		if (at + n > evcap) n = evcap - at;
		ok = put(fd, &S.ev[at], n * sizeof(Ev));
		i += n;
	}
	uint32_t sbytes = S.smp ? (sm1 - sm0) * sizeof(Smp) : 0;
	ok = ok && put(fd, "SMPL", 4) && put(fd, &sbytes, 4);
	for (uint32_t i = sm0; S.smp && i < sm1 && ok; i++) ok = put(fd, &S.smp[i % S.smp_cap], sizeof(Smp));
	{
		/* thread waits that overlap the saved window */
		uint32_t t_first = nf ? S.fr[f_first & S.fr_mask].t_begin : 0, n = S.tw_n, k0 = n > TWAIT_N ? n - TWAIT_N : 0;
		uint32_t cnt = 0;
		for (uint32_t k = k0; k < n; k++) if ((int32_t)(S.tw[k & (TWAIT_N - 1)].t1 - t_first) >= 0) cnt++;
		uint32_t bytes = cnt * sizeof(TWait);
		ok = ok && put(fd, "TWAI", 4) && put(fd, &bytes, 4);
		for (uint32_t k = k0; k < n && ok; k++) {
			const TWait *w = &S.tw[k & (TWAIT_N - 1)];
			if ((int32_t)(w->t1 - t_first) >= 0) ok = put(fd, w, sizeof *w);
		}
	}
	if (ok && S.hw && S.hw->save) ok = S.hw->save((int)fd, f_first, f_last, ev0, ev1);
	ok = ok && chunk(fd, "END ", 0, 0);
	ok = (sceIoClose(fd) >= 0) && ok;
	if (!ok) { sceIoRemove(path); S.frozen = was_frozen; S.busy = 0; return -1; }

	/* start a fresh window */
	S.busy = 0;
	S.fr_n = 0;
	S.ev_n = 0;
	S.smp_n = 0;
	S.frozen = 0;
	if (S.hw && S.hw->saved) S.hw->saved();
	S.save_reason = 0;
	return num;
}

/* ------------------------------------------------------------------ the interface to sprof2_hw.c */
void sprof__hw_set(const sprof__hw_ops *ops) { S.hw = ops; }
uint32_t sprof__frame_cap(void) { return S.on ? S.fr_mask + 1 : 0; }
uint32_t sprof__ev_mark(void) { return S.ev_n; }
void sprof__ev_rewind(uint32_t mark) { S.ev_n = mark; }

uint32_t sprof__burst(uint32_t hz, uint32_t reps)
{
	if (!S.on) return 0;
	int running = S.vt >= 0;         /* the normal sampler: stopped for the burst, started again after */
	if (running) sampler_stop();
	uint32_t s0 = S.smp_n, f0 = S.frozen;
	S.frozen = 0;
	if (hz && S.smp) sampler_start(hz);
	for (uint32_t k = 0; k < reps; k++) work_unit(0);
	if (hz && S.smp) sampler_stop();
	uint32_t n = S.smp_n - s0;
	S.smp_n = s0;                    /* calibration samples belong to no frame */
	S.frozen = f0;
	if (running) sampler_start(S.cfg.sampler_hz);
	return n;
}

/* ------------------------------------------------------------------ capture version 3: GE time, scenes, notes, GEDIAG */
void sprof_ge_time(uint32_t busy_us, uint32_t replay_us)
{
	if (!S.on) return;
	if (S.frame_open) { S.cur.ge_busy_us = busy_us; S.cur.ge_replay_us = replay_us; return; }
	if (S.fr_n && !S.frozen) {
		Frame *f = &S.fr[(S.fr_n - 1) & S.fr_mask];
		f->ge_busy_us = busy_us;
		f->ge_replay_us = replay_us;
	}
}

int sprof_scene(const char *name)
{
	if (!S.on || S.frame_open) return -1;
	int num = -1;
	if (S.fr_n >= S.cfg.scene_min_frames && S.dir[0]) {
		S.save_reason = 1;
		num = sprof_capture_save();
	} else {
		/* too short to keep: drop it, so that the next scene's capture holds only the next scene */
		S.fr_n = 0;
		S.ev_n = 0;
		S.smp_n = 0;
		S.frozen = 0;
		if (S.hw && S.hw->saved) S.hw->saved();
	}
	snprintf(S.scene, sizeof S.scene, "%s", name ? name : "");
	return num;
}

void sprof_note(const char *key, const char *value)
{
	if (!S.on) return;
	int n = snprintf(S.notes + S.notes_len, sizeof S.notes - S.notes_len, "%s=%s\n", key ? key : "", value ? value : "");
	if (n > 0 && S.notes_len + (uint32_t)n < sizeof S.notes) S.notes_len += (uint32_t)n;
}

int sprof_gediag_start(const char *const *names, uint32_t n, uint32_t frames_per_step, uint32_t rounds,
                       void (*apply)(int flag, void *user), void *user)
{
	if (!S.on || S.gd_on || !names || !n || n > 32 || !apply) return -1;
	S.gd_names = names;
	S.gd_n = n;
	S.gd_fps = frames_per_step ? frames_per_step : 30;
	S.gd_rounds = rounds ? rounds : 2;
	S.gd_apply = apply;
	S.gd_user = user;
	S.gd_step = 0;
	S.gd_in_step = 0;
	S.gd_on = 1;
	return 0;
}

int sprof_gediag_running(void) { return S.on && S.gd_on; }

/* the profiler's own Memory Stick writes (sprof2_log.c, captures): not counted as the game's I/O */
int sprof__io_begin_own(void)
{
	if (!S.on) return 0;
	int was = S.busy;
	S.busy = 1;
	return 2 | (was ? 1 : 0);
}

void sprof__io_end_own(int marked)
{
	if (marked & 2) S.busy = marked & 1;
}
