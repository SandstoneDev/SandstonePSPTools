/*
 * gesamp.c - user-mode GE load sampler. See gesamp.h for the method and the rules.
 *
 * Threads and contexts:
 *  - sampler thread (config.priority): writes the state counters, age histogram, ranges.
 *  - application GU thread (via the wraps): writes exposure state and the capture table.
 *  - GE interrupt (gesamp_note_finish / gesamp_note_signal): writes drain state.
 * Every counter has exactly one writer; readers copy word by word (32-bit loads are
 * atomic on Allegrex). A snapshot may be off by one sample between fields, which is why
 * statistics are computed from the sum of the state counters, not from `samples`.
 */
#include "gesamp.h"
#include "gesamp_internal.h"

#include <pspge.h>
#include <pspkernel.h>
#include <pspthreadman.h>
#include <psputils.h>
#include <string.h>
#include <malloc.h>
#include <stdlib.h>

/* GE command numbers (Sony GE Command Reference / uOFW ge.h). */
#define CMD_NOP    0x00
#define CMD_VADDR  0x01
#define CMD_PRIM   0x04
#define CMD_BEZIER 0x05
#define CMD_SPLINE 0x06
#define CMD_JUMP   0x08
#define CMD_CALL   0x0A
#define CMD_RET    0x0B
#define CMD_END    0x0C
#define CMD_SIGNAL 0x0E
#define CMD_FINISH 0x0F
#define CMD_BASE   0x10
#define CMD_SCISSOR1 0xD4
#define CMD_SCISSOR2 0xD5

#define SIG_FIFO 16
#define QTABLE   4
#define SCAN_MAX 6

static inline unsigned now_us(void) { return sceKernelGetSystemTimeLow(); }
static inline volatile unsigned *uncached(unsigned addr) { return (volatile unsigned *)((addr & 0x1FFFFFFFu) | 0x40000000u); }

/* ------------------------------------------------------------------ state */
static gesamp_config s_cfg;
static volatile gesamp_counters s_c;
/* Status bits, one word per writer (a |= from two contexts could lose a bit). */
static volatile unsigned s_status;        /* GU/application thread */
static volatile unsigned s_status_samp;   /* sampler thread        */
static volatile unsigned s_status_irq;    /* GE interrupt          */
static volatile int s_active, s_quit, s_paused;
static SceUID s_thid = -1;

/* ranges: full 28-bit addresses */
static volatile unsigned s_nranges;
static unsigned s_lo[GESAMP_MAX_RANGES], s_hi[GESAMP_MAX_RANGES];
static const char *s_names[GESAMP_MAX_RANGES];

/* exposure state (GU thread) */
static volatile unsigned s_t_lp;           /* time of the last PRIM/CALL exposure */
static volatile int s_lp_valid;
static volatile unsigned s_last_prim, s_last_vaddr;
static volatile int s_prim_known, s_vaddr_known;
static struct { int qid; unsigned prev; } s_q[QTABLE];
static unsigned s_qnext;

/* drain state */
#define FIN_FIFO 4
static volatile unsigned s_fin_t[FIN_FIFO], s_fin_lp[FIN_FIFO];   /* FINISH exposure, last prim then (0 = none) */
static volatile unsigned s_fin_head, s_fin_tail;
static volatile unsigned s_stale_lp = 0xFFFFFFFFu;   /* sampler: s_t_lp value judged too old (32-bit wrap guard) */
static volatile unsigned s_sig_id[SIG_FIFO], s_sig_t[SIG_FIFO], s_sig_lp[SIG_FIFO];
static volatile unsigned s_sig_head, s_sig_tail;
static volatile unsigned s_lat_fin = 0xFFFFFFFFu, s_lat_sig = 0xFFFFFFFFu;
static volatile unsigned s_drain, s_drain_forced;
static volatile int s_drain_have;

/* frames / windows */
static gesamp_counters s_fb, s_ws;
static unsigned s_t_fb;
static int s_frame_open;
static unsigned s_frame_index, s_window_count, s_window_done_frames;
static gesamp_stats s_frame_stats, s_window_stats;

/* replay probe */
typedef struct { unsigned start, end; int qid; } captured_list;
static volatile int s_replay_req, s_armed, s_in_replay;
static captured_list s_cap[GESAMP_MAX_LISTS];
static volatile unsigned s_ncap;
static volatile int s_cap_overflow, s_ctx_tried, s_ctx_ok;
static PspGeContext s_ctx_start __attribute__((aligned(16)));
static PspGeContext s_ctx_end __attribute__((aligned(16)));
static unsigned s_empty_list[4] __attribute__((aligned(16)));
static unsigned s_overhead_us = 0xFFFFFFFFu, s_overhead_extra_us;   /* first list, each further list */
static gesamp_replay s_replay;

/* pass replay probe */
static volatile int s_pass_req;
static int s_replay_run, s_pass_run;      /* what the armed frame runs at frame_end */
static unsigned s_pass_reps, s_pass_flags, s_pass_run_reps, s_pass_run_flags;
static unsigned s_pass_lo = 0, s_pass_hi = 0xFFFFu;
static gesamp_pass_replay s_pass;
static unsigned s_mk_sg[GESAMP_MAX_PASSES], s_mk_list[GESAMP_MAX_PASSES];   /* signal index, list */
static int s_mk_id[GESAMP_MAX_PASSES];
static unsigned s_nmk;
static unsigned s_patch_addr[GESAMP_MAX_PATCH], s_patch_orig[GESAMP_MAX_PATCH];
static unsigned s_npatch;
/* every CONTINUE SIGNAL + END of the captured lists: address, original SIGNAL and END words */
static unsigned s_sg_addr[GESAMP_MAX_SIGNALS], s_sg_word[GESAMP_MAX_SIGNALS], s_sg_end[GESAMP_MAX_SIGNALS];
static unsigned s_nsg;
/* forward JUMPs of the top-level lists (sceGuGetMemory): word address, 28-bit target, address of
 * the BASE word right before it (0 = none) - the copies move them */
#define GESAMP_MAX_JUMPS 1024
static unsigned s_jp_addr[GESAMP_MAX_JUMPS], s_jp_target[GESAMP_MAX_JUMPS], s_jp_base[GESAMP_MAX_JUMPS];
static unsigned s_njp;
static unsigned s_prologue[8] __attribute__((aligned(16)));
static unsigned s_flush_list[16] __attribute__((aligned(64)));   /* GESAMP_PASS_FLUSH: CALL + FINISH */
static unsigned s_flush_sub[16] __attribute__((aligned(64)));    /* ... the CALLed sub-list: RET */
static int s_flush_on;

/* Diagnostic trace (gesamp_set_trace): called between GE operations of the probes, GE idle. */
static gesamp_trace_fn s_trace;
#define TRACE(what, a, b) do { if (s_trace) s_trace((what), (unsigned)(a), (unsigned)(b)); } while (0)
static void flush_line(unsigned addr);

/* What the list walk collects for the pass replay (NULL for the frame replay). */
typedef struct {
	unsigned list;         /* index of the top-level list being walked */
	int too_many_markers;
	int too_many_patches;
	int too_many_signals;
	int too_many_jumps;
} walk_ctx;

/* ------------------------------------------------------------------ helpers */
static unsigned age_bucket(unsigned age)
{
	if (age < 8) return 0;
	unsigned b = 32u - (unsigned)__builtin_clz(age) - 3u;
	return b >= GESAMP_AGE_BUCKETS ? GESAMP_AGE_BUCKETS - 1 : b;
}

static unsigned full_addr(unsigned base_word, unsigned vaddr_word)
{
	return ((base_word & 0x0F0000u) << 8) | (vaddr_word & 0xFFFFFFu);
}

static void attribute(unsigned vaddr_word)
{
	const unsigned addr = full_addr((unsigned)sceGeGetCmd(CMD_BASE), vaddr_word);
	const unsigned n = s_nranges;
	unsigned i;
	for (i = 0; i < n; ++i)
		if (addr >= s_lo[i] && addr < s_hi[i]) break;
	if (i == n) i = GESAMP_MAX_RANGES;
	s_c.range[i]++;
	s_c.busy_attributed++;
}

static void sample_once(void)
{
	const int timed = (s_c.body_n * 16u) <= s_c.samples;   /* ~every 16th sample */
	const unsigned t0 = timed ? now_us() : 0;
	const int st = sceGeDrawSync(1);
	int busy = 0;
	unsigned vaddr_word = 0;
	int have_vaddr = 0;

	switch (st) {
	case 2:
		s_c.drawing++;
		busy = 1;
		break;
	case 3:
		s_status_samp |= GESAMP_ST_STALL_SEEN;
		if (s_cfg.classify_stalls) {
			const unsigned ps = (unsigned)sceGeGetCmd(CMD_PRIM) & 0xFFFFFFu;
			vaddr_word = (unsigned)sceGeGetCmd(CMD_VADDR);
			have_vaddr = 1;
			const int behind = (s_prim_known && ps != s_last_prim) ||
			                   (s_vaddr_known && (vaddr_word & 0xFFFFFFu) != s_last_vaddr);
			if (behind) {
				s_c.stall_behind++;
				busy = 1;
			} else {
				const unsigned t = now_us();
				const unsigned lp = s_t_lp;
				unsigned age = (s_lp_valid && lp != s_stale_lp) ? t - lp : 0xFFFFFFFFu;
				const unsigned drain = s_drain_forced ? s_drain_forced : s_drain;
				if (age != 0xFFFFFFFFu && age >= 1000000u) {   /* > 1 s: never young again, even after the 71.6 min wrap */
					s_stale_lp = lp;
					age = 0xFFFFFFFFu;
				}
				s_c.age_hist[age_bucket(age)]++;
				if (age < drain) {
					s_c.stall_young++;
					busy = 1;
				} else {
					s_c.stall_old++;
				}
			}
		} else {
			s_c.stall_old++;
		}
		break;
	case 0: s_c.done++; break;
	case 1: s_c.queued++; break;
	case 4: s_c.paused++; break;
	default: s_c.errors++; break;
	}

	if (busy && s_cfg.attribution) {
		if (!have_vaddr) vaddr_word = (unsigned)sceGeGetCmd(CMD_VADDR);
		attribute(vaddr_word);
	}
	s_c.samples++;
	if (timed) {
		s_c.body_us += now_us() - t0;
		s_c.body_n++;
	}
}

static int sampler_thread(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	while (!s_quit) {
		if (s_active && !s_paused) sample_once();
		sceKernelDelayThread(s_cfg.period_us);
	}
	return 0;
}

/* ------------------------------------------------------------------ drain */
static void drain_update(unsigned obs)
{
	if (obs > 20000u) return;   /* a backlog this long is not a per-draw drain */
	if (!s_drain_have) {
		s_drain = obs;
		s_drain_have = 1;
	} else {
		s_drain = (unsigned)((int)s_drain + ((int)obs - (int)s_drain) / 4);
	}
	s_status_irq |= GESAMP_ST_DRAIN_VALID;
}

/* R = interrupt time - exposure time. R near the minimum seen = the GE was already idle
 * when the command was exposed (censored: we only learn drain <= x). Otherwise the GE
 * finished the exposed primitives R - latency after the exposure, x + R - latency after
 * the last primitive was exposed. */
static void drain_observe(unsigned t_irq, unsigned t_expose, unsigned t_lp, int lp_valid, volatile unsigned *lat)
{
	const unsigned r = t_irq - t_expose;
	if (r < *lat) *lat = r;
	if (r <= *lat + 15u || !lp_valid) {
		s_c.drain_censored++;
		return;
	}
	s_c.drain_obs++;
	drain_update((t_expose - t_lp) + r - *lat);
}

void gesamp_note_finish(void)
{
	const unsigned t = now_us();
	s_status_irq |= GESAMP_ST_FINISH_SEEN;
	if (s_in_replay || s_fin_tail == s_fin_head) return;
	{   /* FINISH callbacks arrive in list order: pair with the oldest pending exposure */
		const unsigned slot = s_fin_tail % FIN_FIFO;
		const unsigned ft = s_fin_t[slot], lp = s_fin_lp[slot];
		s_fin_tail = s_fin_tail + 1;
		drain_observe(t, ft, lp, lp != 0, &s_lat_fin);
	}
}

void gesamp_note_signal(int id)
{
	const unsigned t = now_us();
	s_status_irq |= GESAMP_ST_SIGNAL_SEEN;
	if (s_in_replay) return;
	{   /* Find the matching pending exposure. Entries before it were never answered (stale).
	     * No match: the exposure was not recorded; leave the queue alone. */
		unsigned i;
		for (i = s_sig_tail; i != s_sig_head; ++i) {
			const unsigned slot = i % SIG_FIFO;
			if (s_sig_id[slot] == ((unsigned)id & 0xFFFFu)) {
				const unsigned st = s_sig_t[slot], lp = s_sig_lp[slot];
				s_sig_tail = i + 1;
				drain_observe(t, st, lp, lp != 0, &s_lat_sig);
				return;
			}
		}
	}
}

/* ------------------------------------------------------------------ exposure hook */
static unsigned *q_prev(int qid)
{
	unsigned i;
	for (i = 0; i < QTABLE; ++i)
		if (s_q[i].qid == qid) return &s_q[i].prev;
	return 0;
}

/* A list address the scan may read backwards from: VRAM or user RAM, with room before it. */
static int readable_list_addr(unsigned a)
{
	return (a >= 0x04000000u + 4u * SCAN_MAX && a <= 0x04200000u) ||
	       (a >= 0x08800000u + 4u * SCAN_MAX && a <= 0x0C000000u);
}

static void scan_exposure(unsigned prev, unsigned stall, unsigned t)
{
	/* Unknown queue (enqueued before gesamp_start): read only PRIM/VADDR/BASE. */
	unsigned avail = (prev && stall > prev) ? (stall - prev) / 4u : 3u;
	if (prev && stall <= prev) return;
	if (!readable_list_addr(stall)) return;
	if (avail > SCAN_MAX) avail = SCAN_MAX;
	if (!avail) return;
	volatile unsigned *p = uncached(stall);
	const unsigned c1 = p[-1] >> 24;
	unsigned skip = 0, i, sig_id = 0;
	int fin = 0, sig = 0;

	if (c1 == CMD_END && avail >= 2 && (p[-2] >> 24) == CMD_FINISH) {
		fin = 1;
		skip = 2;
	} else if (c1 == CMD_NOP && avail >= 3 && (p[-2] >> 24) == CMD_END && (p[-3] >> 24) == CMD_SIGNAL) {
		sig = 1;
		sig_id = p[-3] & 0xFFFFu;
		skip = 3;
	}
	/* Newest PRIM/BEZIER/SPLINE/CALL in the window (before the FINISH/SIGNAL tail). */
	for (i = skip + 1; i <= avail; ++i) {
		const unsigned w = p[-(int)i], c = w >> 24;
		if (c == CMD_PRIM || c == CMD_BEZIER || c == CMD_SPLINE) {
			unsigned j;
			s_last_prim = w & 0xFFFFFFu;
			s_prim_known = (c == CMD_PRIM);
			for (j = i + 1; j <= avail; ++j) {
				const unsigned v = p[-(int)j];
				if ((v >> 24) == CMD_VADDR) {
					s_last_vaddr = v & 0xFFFFFFu;
					s_vaddr_known = 1;
					break;
				}
			}
			s_t_lp = t;
			s_lp_valid = 1;
			s_c.prim_exposures++;
			break;
		}
		if (c == CMD_CALL) {
			s_prim_known = 0;
			s_vaddr_known = 0;
			s_t_lp = t;
			s_lp_valid = 1;
			s_c.prim_exposures++;
			break;
		}
	}
	if (fin) {
		const unsigned head = s_fin_head;
		if (head - s_fin_tail < FIN_FIFO) {
			const unsigned slot = head % FIN_FIFO;
			s_fin_t[slot] = t;
			s_fin_lp[slot] = s_lp_valid ? s_t_lp : 0;
			s_fin_head = head + 1;
		}
	} else if (sig) {
		const unsigned head = s_sig_head;
		if (head - s_sig_tail < SIG_FIFO) {
			const unsigned slot = head % SIG_FIFO;
			s_sig_id[slot] = sig_id;
			s_sig_t[slot] = t;
			s_sig_lp[slot] = s_lp_valid ? s_t_lp : 0;
			s_sig_head = head + 1;
		}
	}
}

static void expose_hook(int kind, int qid, const void *list, const void *stall, int cbid)
{
	(void)cbid;
	if (s_in_replay) return;
	s_status |= GESAMP_ST_WRAPS;   /* the GU thread is this word's only writer */
	const int timed = (s_c.wrap_n * 16u) <= s_c.exposures;
	const unsigned t = now_us();
	const unsigned st = (unsigned)stall & 0x1FFFFFFFu;

	if (kind == GESAMP_EXPOSE_PRE_ENQUEUE) {
		if (s_armed && !s_ctx_tried && s_ncap == 0) {
			s_ctx_tried = 1;
			if (sceGeDrawSync(1) == 0) s_ctx_ok = sceGeSaveContext(&s_ctx_start) == 0;
		}
		return;
	}
	s_status |= GESAMP_ST_EXPOSURES;
	s_c.exposures++;

	if (kind == GESAMP_EXPOSE_ENQUEUE) {
		if (qid >= 0) {
			const unsigned start = (unsigned)list & 0x1FFFFFFFu;
			unsigned *prev = q_prev(qid);
			if (!prev) {
				prev = &s_q[s_qnext % QTABLE].prev;
				s_q[s_qnext % QTABLE].qid = qid;
				s_qnext++;
			}
			*prev = st ? st : start;
			if (st > start) scan_exposure(start, st, t);
			if (s_armed) {
				const unsigned n = s_ncap;
				if (n < GESAMP_MAX_LISTS) {
					s_cap[n].start = start;
					s_cap[n].end = st;
					s_cap[n].qid = qid;
					s_ncap = n + 1;
				} else {
					s_cap_overflow = 1;
				}
			}
		}
	} else {
		unsigned *prev = q_prev(qid);
		scan_exposure(prev ? *prev : 0, st, t);
		if (prev) *prev = st;
		if (s_armed) {
			unsigned i;
			for (i = 0; i < s_ncap; ++i)
				if (s_cap[i].qid == qid) s_cap[i].end = st;
		}
	}
	if (timed) {
		s_c.wrap_us += now_us() - t;
		s_c.wrap_n++;
	}
}

/* ------------------------------------------------------------------ public */
static void unhook(void)
{
	gesamp_hook.expose = 0;
	gesamp_hook.frame_begin = 0;
	gesamp_hook.frame_end = 0;
	gesamp_hook.note_finish = 0;
	gesamp_hook.note_signal = 0;
}

void gesamp_default_config(gesamp_config *c)
{
	c->priority = 0x11;
	c->period_us = 1000;
	c->stack_size = 0x1000;
	c->attribution = 0;       /* opt-in: right only for geometry-bound draws */
	c->classify_stalls = 0;   /* research only: sh/shd were wrong on hardware */
	c->window_frames = 60;
	c->replay_every = 0;
}

int gesamp_start(const gesamp_config *config)
{
	if (s_thid >= 0) return 0;
	if (config) s_cfg = *config;
	else gesamp_default_config(&s_cfg);
	if (!s_cfg.period_us) s_cfg.period_us = 1000;
	if (!s_cfg.stack_size) s_cfg.stack_size = 0x1000;
	if (!s_cfg.window_frames) s_cfg.window_frames = 60;
	if (s_cfg.priority <= 0) s_cfg.priority = 0x11;

	memset((void *)&s_c, 0, sizeof(s_c));
	s_status = s_status_samp = s_status_irq = 0;
	gesamp_hook.expose = expose_hook;   /* GESAMP_ST_WRAPS is set on the first call */
	gesamp_hook.frame_begin = gesamp_frame_begin;
	gesamp_hook.frame_end = gesamp_frame_end;
	gesamp_hook.note_finish = gesamp_note_finish;
	gesamp_hook.note_signal = gesamp_note_signal;
	s_quit = 0;
	s_active = 1;
	s_paused = 0;
	s_thid = sceKernelCreateThread("gesamp", sampler_thread, s_cfg.priority, (int)s_cfg.stack_size, 0, 0);
	if (s_thid < 0 || sceKernelStartThread(s_thid, 0, 0) < 0) {
		if (s_thid >= 0) sceKernelDeleteThread(s_thid);
		s_thid = -1;
		s_status |= GESAMP_ST_THREAD_FAIL;
		unhook();
		return 0;
	}
	s_status |= GESAMP_ST_RUNNING;
	gesamp_snapshot(&s_ws);
	s_window_count = 0;
	return 1;
}

void gesamp_stop(void)
{
	if (s_thid < 0) return;
	s_quit = 1;
	sceKernelWaitThreadEnd(s_thid, 0);
	sceKernelDeleteThread(s_thid);
	s_thid = -1;
	unhook();
	s_status &= ~(unsigned)GESAMP_ST_RUNNING;
}

unsigned gesamp_status(void) { return s_status | s_status_samp | s_status_irq; }
void gesamp_set_active(int active) { s_active = active ? 1 : 0; }
void gesamp_force_drain_us(unsigned us) { s_drain_forced = us; }
void gesamp_reset_drain(void) { s_drain_have = 0; s_drain = 0; }
void gesamp_set_stall_fix(int on) { gesamp_hook.stall_fix = on ? 1 : 0; }

int gesamp_add_range(const void *start, unsigned size, const char *name)
{
	const unsigned n = s_nranges;
	if (n >= GESAMP_MAX_RANGES || !size) return -1;
	s_lo[n] = (unsigned)start & 0x0FFFFFFFu;
	s_hi[n] = s_lo[n] + size;
	s_names[n] = name;
	s_nranges = n + 1;
	return (int)n;
}

void gesamp_clear_ranges(void) { s_nranges = 0; }
unsigned gesamp_range_count(void) { return s_nranges; }
const char *gesamp_range_name(unsigned i) { return i < s_nranges ? s_names[i] : 0; }

void gesamp_snapshot(gesamp_counters *out)
{
	const volatile unsigned *src = (const volatile unsigned *)&s_c;
	unsigned *dst = (unsigned *)out;
	unsigned i;
	for (i = 0; i < sizeof(gesamp_counters) / sizeof(unsigned); ++i) dst[i] = src[i];
	out->time_us = now_us();
}

void gesamp_diff(const gesamp_counters *a, const gesamp_counters *b, gesamp_stats *o)
{
	unsigned i;
	memset(o, 0, sizeof(*o));
	const unsigned drawing = b->drawing - a->drawing;
	const unsigned behind = b->stall_behind - a->stall_behind;
	const unsigned young = b->stall_young - a->stall_young;
	const unsigned old = b->stall_old - a->stall_old;
	const unsigned done = b->done - a->done;
	const unsigned queued = b->queued - a->queued;
	const unsigned other = (b->paused - a->paused) + (b->errors - a->errors);
	const unsigned n = drawing + behind + young + old + done + queued + other;
	const float k = n ? 100.0f / (float)n : 0.0f;
	const unsigned el = b->time_us - a->time_us;

	o->elapsed_ms = (float)el / 1000.0f;
	o->samples = n;
	o->rate_khz = el ? (float)n * 1000.0f / (float)el : 0.0f;
	o->drawing_pct = k * (float)drawing;
	o->stalling_pct = k * (float)(behind + young + old);
	o->done_pct = k * (float)done;
	o->queued_pct = k * (float)queued;
	o->fe_pct = o->drawing_pct;
	o->sh_pct = k * (float)(drawing + behind);
	o->shd_pct = k * (float)(drawing + behind + young);
	o->ub_pct = n ? 100.0f - o->done_pct : 0.0f;
	o->busy_pct = o->fe_pct;
	o->busy_ms = o->busy_pct * o->elapsed_ms / 100.0f;
	o->drain_us = (float)(s_drain_forced ? s_drain_forced : s_drain);
	o->drain_obs = b->drain_obs - a->drain_obs;
	o->drain_censored = b->drain_censored - a->drain_censored;
	o->exposures = b->exposures - a->exposures;
	o->prim_exposures = b->prim_exposures - a->prim_exposures;
	{
		const unsigned bn = b->body_n - a->body_n, wn = b->wrap_n - a->wrap_n;
		o->sample_cost_us = bn ? (float)(b->body_us - a->body_us) / (float)bn : 0.0f;
		o->sampler_cpu_pct = o->sample_cost_us * o->rate_khz / 10.0f;   /* us * kHz / 1000 * 100 */
		o->wrap_cost_us = wn ? (float)(b->wrap_us - a->wrap_us) / (float)wn : 0.0f;
	}
	for (i = 0; i < GESAMP_AGE_BUCKETS; ++i) o->age_hist[i] = b->age_hist[i] - a->age_hist[i];
	for (i = 0; i <= GESAMP_MAX_RANGES; ++i) o->range[i] = b->range[i] - a->range[i];
	o->busy_attributed = b->busy_attributed - a->busy_attributed;
}

const gesamp_stats *gesamp_frame_stats(void) { return &s_frame_stats; }
const gesamp_stats *gesamp_window_stats(void) { return &s_window_stats; }
unsigned gesamp_window_frames(void) { return s_window_done_frames; }
const gesamp_replay *gesamp_last_replay(void) { return &s_replay; }
void gesamp_request_replay(void) { s_replay_req = 1; }
const gesamp_pass_replay *gesamp_last_pass_replay(void) { return &s_pass; }

void gesamp_request_pass_replay(unsigned reps, unsigned flags)
{
	s_pass_reps = reps ? (reps > 8u ? 8u : reps) : 3u;
	s_pass_flags = flags;
	s_pass_req = 1;
}

void gesamp_set_trace(gesamp_trace_fn fn) { s_trace = fn; }

void gesamp_set_pass_ids(unsigned lo, unsigned hi)
{
	s_pass_lo = lo & 0xFFFFu;
	s_pass_hi = hi & 0xFFFFu;
}

int gesamp_top(gesamp_top_entry *out, int n)
{
	const gesamp_stats *w = &s_window_stats;
	const unsigned nr = s_nranges;
	unsigned used[GESAMP_MAX_RANGES + 1];
	int k = 0;
	memset(used, 0, sizeof(used));
	if (!w->busy_attributed || n <= 0) return 0;
	while (k < n) {
		unsigned best = 0, bi = 0xFFFFFFFFu, i;
		for (i = 0; i <= GESAMP_MAX_RANGES; ++i) {
			if (i < GESAMP_MAX_RANGES && i >= nr) continue;
			if (!used[i] && w->range[i] > best) {
				best = w->range[i];
				bi = i;
			}
		}
		if (bi == 0xFFFFFFFFu) break;
		used[bi] = 1;
		out[k].name = bi < GESAMP_MAX_RANGES ? s_names[bi] : 0;
		out[k].samples = best;
		out[k].pct = 100.0f * (float)best / (float)w->busy_attributed;
		out[k].ms_per_frame = s_window_done_frames
			? out[k].pct / 100.0f * w->busy_ms / (float)s_window_done_frames : 0.0f;
		++k;
	}
	return k;
}

void gesamp_frame_begin(void)
{
	if (s_thid < 0 || s_frame_open) return;
	gesamp_snapshot(&s_fb);
	s_t_fb = s_fb.time_us;
	s_frame_open = 1;
	if (s_cfg.replay_every && (s_frame_index % s_cfg.replay_every) == 0) s_replay_req = 1;
	if (s_replay_req || s_pass_req) {
		s_replay_run = s_replay_req;
		s_pass_run = s_pass_req;
		s_pass_run_reps = s_pass_reps;
		s_pass_run_flags = s_pass_flags;
		s_replay_req = 0;
		s_pass_req = 0;
		s_ncap = 0;
		s_cap_overflow = 0;
		s_ctx_tried = 0;
		s_ctx_ok = 0;
		s_armed = 1;
	}
}

/* Walks a display list the way the GE will: follows sceGuGetMemory jumps forward inside
 * the list and CALLs into sub-lists (depth 3). Refuses anything the replay cannot run
 * without callbacks or cannot prove: SIGNAL behaviors other than CONTINUE, backward jumps,
 * jumps out of the list (sub-lists: more than 1 MB ahead), too many words. end = 0 means a
 * CALLed sub-list (ends at RET).
 * With w it also collects every CONTINUE SIGNAL followed by END (any depth, once: the
 * replays turn them into NOP NOP), the pass markers among them (id in the pass range,
 * top-level lists only) and every SCISSOR1/2 word (any depth, once). */
static void note_patch(unsigned addr, walk_ctx *w)
{
	unsigned i;
	for (i = 0; i < s_npatch; ++i)
		if (s_patch_addr[i] == addr) return;
	if (s_npatch >= GESAMP_MAX_PATCH) {
		w->too_many_patches = 1;
		return;
	}
	s_patch_addr[s_npatch++] = addr;
}

static int note_signal(unsigned addr, walk_ctx *w)
{
	unsigned i;
	for (i = 0; i < s_nsg; ++i)
		if (s_sg_addr[i] == addr) return (int)i;
	if (s_nsg >= GESAMP_MAX_SIGNALS) {
		w->too_many_signals = 1;
		return -1;
	}
	s_sg_addr[s_nsg] = addr;
	return (int)s_nsg++;
}

static int scan_list(unsigned addr, unsigned end, int depth, unsigned *words, walk_ctx *w)
{
	unsigned base = 0, base_at = 0;
	for (;;) {
		if (end && addr >= end) return GESAMP_REPLAY_OK;
		if (++*words > (1u << 20)) return GESAMP_REPLAY_UNSAFE;
		const unsigned cw = *uncached(addr), c = cw >> 24;
		if (c == CMD_BASE) {
			base = cw & 0x0F0000u;
			base_at = addr & 0x1FFFFFFFu;
		} else if (c == CMD_JUMP) {
			/* Only forward jumps (sceGuGetMemory skips its data): no loop. Inside the list's own
			 * end, or for a CALLed sub-list (no known end; a baked list with sceGuClear has
			 * one), at most 1 MB ahead. */
			const unsigned target = (base << 8) | (cw & 0xFFFFFFu), here = addr & 0x0FFFFFFFu;
			if (target <= here) return GESAMP_REPLAY_UNSAFE;
			if (end ? target > (end & 0x0FFFFFFFu) : target - here > (1u << 20))
				return GESAMP_REPLAY_UNSAFE;
			if (w && depth == 0) {
				if (s_njp >= GESAMP_MAX_JUMPS) {
					w->too_many_jumps = 1;
				} else {
					s_jp_addr[s_njp] = addr & 0x1FFFFFFFu;
					s_jp_target[s_njp] = target;
					s_jp_base[s_njp] = (base_at && base_at + 4u == (addr & 0x1FFFFFFFu)) ? base_at : 0;
					++s_njp;
				}
			}
			addr = (addr & 0xF0000000u) | target;
			continue;
		} else if (c == CMD_CALL) {
			int r;
			if (depth >= 3) return GESAMP_REPLAY_UNSAFE;
			r = scan_list((base << 8) | (cw & 0xFFFFFFu), 0, depth + 1, words, w);
			if (r != GESAMP_REPLAY_OK) return r;
		} else if (c == CMD_RET) {
			return end ? GESAMP_REPLAY_UNSAFE : GESAMP_REPLAY_OK;
		} else if (c == CMD_SIGNAL) {
			if (((cw >> 16) & 0xFFu) != 2u) return GESAMP_REPLAY_UNSAFE;   /* only CONTINUE */
			if (w && (*uncached(addr + 4u) >> 24) == CMD_END) {
				const int si = note_signal(addr & 0x1FFFFFFFu, w);
				const unsigned id = cw & 0xFFFFu;
				if (si >= 0 && depth == 0 && id >= s_pass_lo && id <= s_pass_hi) {
					if (s_nmk >= GESAMP_MAX_PASSES - 1) {
						w->too_many_markers = 1;
					} else {
						s_mk_sg[s_nmk] = (unsigned)si;
						s_mk_list[s_nmk] = w->list;
						s_mk_id[s_nmk] = (int)id;
						++s_nmk;
					}
				}
			}
		} else if (w && (c == CMD_SCISSOR1 || c == CMD_SCISSOR2)) {
			note_patch(addr & 0x1FFFFFFFu, w);
		}
		addr += 4;
	}
}

static int list_closed_and_safe(const captured_list *l, unsigned *words, walk_ctx *w)
{
	volatile unsigned *e = uncached(l->end);
	if (l->end < l->start + 8u) return GESAMP_REPLAY_NOT_CLOSED;
	if ((e[-1] >> 24) != CMD_END || (e[-2] >> 24) != CMD_FINISH) return GESAMP_REPLAY_NOT_CLOSED;
	return scan_list(l->start, l->end, 0, words, w);
}

/* Checks shared by both probes: something was captured, the GE is idle, every list is
 * closed and safe to replay without callbacks. Collects signals, markers and scissors. */
static int check_capture(unsigned *words, walk_ctx *w)
{
	unsigned i;
	int st;
	s_nmk = 0;
	s_npatch = 0;
	s_nsg = 0;
	s_njp = 0;
	if (!(s_status & GESAMP_ST_WRAPS)) return GESAMP_REPLAY_NO_WRAPS;
	if (s_cap_overflow) return GESAMP_REPLAY_TOO_MANY;
	if (!s_ncap) return GESAMP_REPLAY_NO_LISTS;
	if (sceGeDrawSync(1) != 0) return GESAMP_REPLAY_BUSY;
	st = GESAMP_REPLAY_OK;
	for (i = 0; i < s_ncap && st == GESAMP_REPLAY_OK; ++i) {
		w->list = i;
		st = list_closed_and_safe(&s_cap[i], words, w);
	}
	if (st == GESAMP_REPLAY_OK && w->too_many_signals) st = GESAMP_REPLAY_PATCH;
	return st;
}

/* ------------------------------------------------------------------ list words */
/* The GE reads lists from memory: patch through the uncached alias, and make sure no
 * dirty D-cache line holding the same words can be written back over the patch later. */
static void put_word(unsigned addr, unsigned value) { *uncached(addr) = value; }
static void writes_done(void) { __asm__ volatile("sync" ::: "memory"); }
static void flush_line(unsigned addr)
{
	addr &= 0x1FFFFFFFu;   /* the cached alias */
	sceKernelDcacheWritebackInvalidateRange((const void *)(addr & ~63u), 64);
}

#define NOP_WORD ((unsigned)CMD_NOP << 24)

/* Saves the original words of every signal pair (and of the scissor words when patch_sc). */
static void save_words(int patch_sc)
{
	unsigned i;
	for (i = 0; i < s_nsg; ++i) {
		flush_line(s_sg_addr[i]);
		flush_line(s_sg_addr[i] + 4u);
		s_sg_word[i] = *uncached(s_sg_addr[i]);
		s_sg_end[i] = *uncached(s_sg_addr[i] + 4u);
	}
	for (i = 0; i < s_npatch; ++i) {
		if (!patch_sc) break;
		flush_line(s_patch_addr[i]);
		s_patch_orig[i] = *uncached(s_patch_addr[i]);
	}
}

/* Every CONTINUE SIGNAL + END becomes NOP NOP for the replays. Replays run without
 * callbacks, so the signals do nothing there; on a PSP-1000 a frame with them (CALLed passes,
 * two signals back to back) ignored later FINISH cuts and once left the GE running after
 * its sync returned (PROFGE b2). Without them a replay raises one interrupt per list. */
static void signals_neutral(void)
{
	unsigned i;
	for (i = 0; i < s_nsg; ++i) {
		put_word(s_sg_addr[i], NOP_WORD);
		put_word(s_sg_addr[i] + 4u, NOP_WORD);
	}
	writes_done();
}

/* Puts every saved word back, reads them back, up to 3 times. 1 = all restored. */
static int restore_words(int patch_sc)
{
	unsigned i, tries;
	for (tries = 0; tries < 3; ++tries) {
		int ok = 1;
		for (i = 0; i < s_nsg; ++i) {
			put_word(s_sg_addr[i], s_sg_word[i]);
			put_word(s_sg_addr[i] + 4u, s_sg_end[i]);
		}
		if (patch_sc)
			for (i = 0; i < s_npatch; ++i) put_word(s_patch_addr[i], s_patch_orig[i]);
		writes_done();
		for (i = 0; i < s_nsg; ++i)
			if (*uncached(s_sg_addr[i]) != s_sg_word[i] || *uncached(s_sg_addr[i] + 4u) != s_sg_end[i]) ok = 0;
		if (patch_sc)
			for (i = 0; i < s_npatch; ++i)
				if (*uncached(s_patch_addr[i]) != s_patch_orig[i]) ok = 0;
		if (ok) return 1;
	}
	return 0;
}

/* ------------------------------------------------------------------ replay */
/* Enqueue + sync of 1 and of 2 empty lists, min of 4 each, once per run. Call with the
 * sampler paused and s_in_replay set. */
static void calibrate_overhead(void)
{
	volatile unsigned *el = uncached((unsigned)s_empty_list);
	unsigned two = 0xFFFFFFFFu, i;
	if (s_overhead_us != 0xFFFFFFFFu) return;
	TRACE("overhead", 0, 0);
	/* the list lives in .bss: a dirty cached line of it must not be written back over
	 * the uncached FINISH/END later */
	flush_line((unsigned)s_empty_list);
	el[0] = (unsigned)CMD_FINISH << 24;
	el[1] = (unsigned)CMD_END << 24;
	writes_done();
	for (i = 0; i < 8; ++i) {
		const unsigned lists = 1u + (i & 1u);
		unsigned k, good = 1, t0, t1;
		t0 = now_us();
		for (k = 0; k < lists; ++k)
			if (sceGeListEnQueue((const void *)el, 0, -1, 0) < 0) good = 0;
		sceGeDrawSync(0);
		t1 = now_us() - t0;
		if (!good) continue;
		if (lists == 1 && t1 < s_overhead_us) s_overhead_us = t1;
		if (lists == 2 && t1 < two) two = t1;
	}
	if (s_overhead_us == 0xFFFFFFFFu) s_overhead_us = 0;
	s_overhead_extra_us = (two != 0xFFFFFFFFu && two > s_overhead_us) ? two - s_overhead_us : 0;
}

static unsigned overhead_for(unsigned lists)
{
	return s_overhead_us + (lists ? lists - 1u : 0u) * s_overhead_extra_us;
}

/* After sceGeDrawSync(0) returned the GE must be idle. 0 = idle at once, 1 = idle within
 * 100 ms (late), 2 = still busy: the queue is reset with sceGeBreak (runaway). */
static int ge_settle(void)
{
	unsigned t0;
	if (sceGeDrawSync(1) == 0) return 0;
	t0 = now_us();
	while (sceGeDrawSync(1) != 0)
		if (now_us() - t0 > 100000u) {
			PspGeBreakParam bp;
			memset(&bp, 0, sizeof(bp));
			sceGeBreak(1, &bp);
			sceGeDrawSync(0);
			return 2;
		}
	return 1;
}

static void read_shadows(unsigned *s)
{
	s[0] = (unsigned)sceGeGetCmd(CMD_CALL);
	s[1] = (unsigned)sceGeGetCmd(CMD_JUMP);
	s[2] = (unsigned)sceGeGetCmd(CMD_BASE);
	s[3] = (unsigned)sceGeGetCmd(CMD_VADDR);
	s[4] = (unsigned)sceGeGetCmd(CMD_PRIM);
}

/* GESAMP_PASS_FLUSH: BASE + CALL a sub-list that only returns, then FINISH + END. */
static void flush_prepare(void)
{
	volatile unsigned *f = uncached((unsigned)s_flush_list), *sub = uncached((unsigned)s_flush_sub);
	const unsigned a = (unsigned)s_flush_sub & 0x0FFFFFFFu;
	flush_line((unsigned)s_flush_list);
	flush_line((unsigned)s_flush_sub);
	sub[0] = NOP_WORD;
	sub[1] = (unsigned)CMD_RET << 24;
	f[0] = ((unsigned)CMD_BASE << 24) | ((a >> 8) & 0x0F0000u);
	f[1] = ((unsigned)CMD_CALL << 24) | (a & 0xFFFFFFu);
	f[2] = (unsigned)CMD_FINISH << 24;
	f[3] = (unsigned)CMD_END << 24;
	writes_done();
}

/* ------------------------------------------------------------------ copies */
static unsigned *s_ring;                 /* cached pointer, 64-byte aligned */
static unsigned s_ring_words, s_ring_cur, s_ring_wraps;
static int s_copy_same;                  /* GESAMP_PASS_COPY_SAME */

static int ring_open(void)
{
	unsigned total = 0, i, bytes;
	for (i = 0; i < s_ncap; ++i) total += (s_cap[i].end - s_cap[i].start) / 4u + 32u;
	bytes = total * 4u * 8u;
	if (bytes < 64u * 1024u) bytes = 64u * 1024u;
	if (bytes > 1024u * 1024u) bytes = total * 4u * 2u > 1024u * 1024u ? total * 4u * 2u : 1024u * 1024u;
	s_ring = (unsigned *)memalign(64, bytes);
	if (!s_ring) return 0;
	s_ring_words = bytes / 4u;
	s_ring_cur = 0;
	s_ring_wraps = 0;
	return 1;
}

static void ring_close(void)
{
	free(s_ring);
	s_ring = 0;
}

/* The next free slot: 64-byte aligned, a 64-byte gap after the previous copy. When the ring is
 * full it starts again, shifted by 16 words each time. */
static unsigned *ring_take(unsigned words)
{
	unsigned *p;
	words = (words + 15u) & ~15u;
	if (s_copy_same) return s_ring;
	if (s_ring_cur + words > s_ring_words) {
		s_ring_wraps++;
		s_ring_cur = (s_ring_wraps * 16u) % 256u;
		if (s_ring_cur + words > s_ring_words) s_ring_cur = 0;
	}
	p = s_ring + s_ring_cur;
	s_ring_cur += words + 16u;
	return p;
}

/* A copy of captured list li for one replay: its signals NOP NOP (unless keep), the signal cut_sg
 * (index into s_sg_*, -1 = none) FINISH + END, its SCISSOR words 0 when small, its forward JUMPs
 * moved into the copy. Written back from the D-cache. 0 = it cannot be moved. */
static unsigned *copy_list(unsigned li, int cut_sg, int small, int keep)
{
	const unsigned start = s_cap[li].start, end = s_cap[li].end, n = (end - start) / 4u;
	unsigned *d = ring_take(n);
	const unsigned dst28 = (unsigned)d & 0x0FFFFFFFu, src28 = start & 0x0FFFFFFFu;
	volatile unsigned *src = uncached(start);
	unsigned i;
	for (i = 0; i < n; ++i) d[i] = src[i];
	if (!keep)
		for (i = 0; i < s_nsg; ++i) {
			const unsigned a = s_sg_addr[i];
			if (a < start || a + 4u >= end) continue;
			d[(a - start) / 4u] = NOP_WORD;
			d[(a - start) / 4u + 1u] = NOP_WORD;
		}
	if (cut_sg >= 0) {
		const unsigned a = s_sg_addr[cut_sg];
		d[(a - start) / 4u] = (unsigned)CMD_FINISH << 24;
		d[(a - start) / 4u + 1u] = (unsigned)CMD_END << 24;
	}
	if (small)
		for (i = 0; i < s_npatch; ++i) {
			const unsigned a = s_patch_addr[i];
			if (a < start || a >= end) continue;
			d[(a - start) / 4u] &= 0xFF000000u;
		}
	for (i = 0; i < s_njp; ++i) {
		const unsigned a = s_jp_addr[i];
		unsigned nt;
		if (a < start || a >= end) continue;
		nt = dst28 + (s_jp_target[i] - src28);
		d[(a - start) / 4u] = ((unsigned)CMD_JUMP << 24) | (nt & 0xFFFFFFu);
		if ((nt & 0x0F000000u) != (s_jp_target[i] & 0x0F000000u)) {
			if (!s_jp_base[i]) return 0;   /* the BASE must change and there is no BASE word to change */
			d[(s_jp_base[i] - start) / 4u] = ((unsigned)CMD_BASE << 24) | ((nt >> 8) & 0x0F0000u);
		}
	}
	sceKernelDcacheWritebackRange(d, n * 4u);
	return d;
}

/* Restores the start-of-frame context, enqueues the prologue (if any) and the first n lists
 * (copies when ptrs, else the captured lists in place) without callbacks, waits for the GE.
 * Elapsed us, 0xFFFFFFFF on a failed enqueue. *settle gets ge_settle(). */
static unsigned replay_lists(unsigned n, unsigned *const *ptrs, const unsigned *prologue, int *settle)
{
	unsigned i, t0;
	int ok = 1;
	if (s_flush_on) {   /* untimed */
		sceGeListEnQueue((const void *)uncached((unsigned)s_flush_list), 0, -1, 0);
		sceGeDrawSync(0);
	}
	/* without a start-of-frame context, start from the end-of-frame one (the state the
	 * frame left), so a 1x1 replay never leaks its scissor into the next replay */
	sceGeRestoreContext(s_ctx_ok ? &s_ctx_start : &s_ctx_end);
	t0 = now_us();
	if (prologue && sceGeListEnQueue((const void *)uncached((unsigned)prologue), 0, -1, 0) < 0) ok = 0;
	for (i = 0; i < n; ++i)
		if (sceGeListEnQueue((const void *)uncached(ptrs ? (unsigned)ptrs[i] : s_cap[i].start), 0, -1, 0) < 0) ok = 0;
	sceGeDrawSync(0);
	t0 = now_us() - t0;
	*settle = ge_settle();
	return ok ? t0 : 0xFFFFFFFFu;
}

static void run_replay(unsigned frame_us)
{
	gesamp_replay r;
	walk_ctx w;
	memset(&r, 0, sizeof(r));
	memset(&w, 0, sizeof(w));
	r.frame = s_frame_index;
	r.frame_ms = (float)frame_us / 1000.0f;
	r.lists = s_ncap;
	r.context = s_ctx_ok;
	r.status = check_capture(&r.words, &w);
	TRACE("frame:check", r.status, s_ncap | (s_nsg << 16));
	if (r.status == GESAMP_REPLAY_OK && sceGeSaveContext(&s_ctx_end) != 0)
		r.status = GESAMP_REPLAY_CONTEXT;   /* cannot put the GE state back afterwards: do not replay */
	if (r.status == GESAMP_REPLAY_OK) {
		const int was_paused = s_paused;
		unsigned t1, over;
		int settle = 0, restored;
		s_paused = 1;
		s_in_replay = 1;
		unsigned *ptrs[GESAMP_MAX_LISTS];
		unsigned i;
		calibrate_overhead();
		s_flush_on = 0;
		s_copy_same = 0;
		r.copied = !w.too_many_jumps && ring_open();
		for (i = 0; i < s_ncap && r.copied; ++i)
			if (!(ptrs[i] = copy_list(i, -1, 0, 0))) r.copied = 0;
		save_words(0);
		if (!r.copied) signals_neutral();
		TRACE("frame:replay", s_ncap, s_nsg | ((unsigned)r.copied << 16));
		t1 = replay_lists(s_ncap, r.copied ? ptrs : 0, 0, &settle);
		read_shadows(r.shadow);
		r.raw_us = t1;
		restored = restore_words(0);
		if (s_ring) ring_close();
		sceGeRestoreContext(&s_ctx_end);
		TRACE("frame:done", t1, (unsigned)settle | ((unsigned)restored << 8));
		s_in_replay = 0;
		s_paused = was_paused;
		if (t1 == 0xFFFFFFFFu) {
			r.status = GESAMP_REPLAY_ENQUEUE;
			t1 = 0;
		}
		if (settle == 2) r.status = GESAMP_REPLAY_RUNAWAY;
		if (!restored) r.status = GESAMP_REPLAY_PATCH;
		over = overhead_for(s_ncap);
		r.overhead_ms = (float)over / 1000.0f;
		r.replay_ms = (float)(t1 > over ? t1 - over : 0) / 1000.0f;
		r.pct = frame_us ? 100.0f * r.replay_ms * 1000.0f / (float)frame_us : 0.0f;
	}
	s_replay = r;
}

/* ------------------------------------------------------------------ pass replay */
static void run_pass_replay(unsigned frame_us)
{
	gesamp_pass_replay r;
	walk_ctx w;
	unsigned pre[GESAMP_MAX_PASSES], vtx[GESAMP_MAX_PASSES];
	unsigned i, k, rep, P, full_max = 0;
	const int fill = (s_pass_run_flags & GESAMP_PASS_FILL) != 0;
	const int keep = (s_pass_run_flags & GESAMP_PASS_KEEP_SIGNALS) != 0;
	int copy = 0;
	s_flush_on = (s_pass_run_flags & GESAMP_PASS_FLUSH) != 0;
	s_copy_same = (s_pass_run_flags & GESAMP_PASS_COPY_SAME) != 0;
	if (s_flush_on) flush_prepare();
	const unsigned t_probe = now_us();

	memset(&r, 0, sizeof(r));
	memset(&w, 0, sizeof(w));
	r.frame = s_frame_index;
	r.frame_ms = (float)frame_us / 1000.0f;
	r.lists = s_ncap;
	r.context = s_ctx_ok;
	r.flags = s_pass_run_flags;
	r.reps = s_pass_run_reps ? s_pass_run_reps : 3u;
	r.restored = 1;
	r.status = check_capture(&r.words, &w);
	if (r.status == GESAMP_REPLAY_OK && w.too_many_markers) r.status = GESAMP_REPLAY_PASSES;
	if (r.status == GESAMP_REPLAY_OK && fill && w.too_many_patches) r.status = GESAMP_REPLAY_PATCH;
	if (!fill) s_npatch = 0;
	if (r.status == GESAMP_REPLAY_OK && sceGeSaveContext(&s_ctx_end) != 0) r.status = GESAMP_REPLAY_CONTEXT;
	r.signals = s_nsg;
	TRACE("pass:check", r.status, s_nmk | (s_npatch << 8) | (s_nsg << 16));

	if (r.status == GESAMP_REPLAY_OK) {
		const int was_paused = s_paused;
		volatile unsigned *pro = uncached((unsigned)s_prologue);
		int ok = 1, mode;
		P = s_nmk + 1u;
		r.passes = P;
		r.patched = s_npatch;
		s_paused = 1;
		s_in_replay = 1;
		calibrate_overhead();
		r.overhead_ms = (float)s_overhead_us / 1000.0f;

		copy = !(s_pass_run_flags & GESAMP_PASS_IN_PLACE) && !w.too_many_jumps && ring_open();
		r.copied = copy;
		save_words(fill);
		if (!keep && !copy) signals_neutral();
		flush_line((unsigned)s_prologue);
		pro[0] = (unsigned)CMD_SCISSOR1 << 24;   /* (0,0) */
		pro[1] = (unsigned)CMD_SCISSOR2 << 24;   /* (0,0): a 1x1 scissor */
		pro[2] = (unsigned)CMD_FINISH << 24;
		pro[3] = (unsigned)CMD_END << 24;
		writes_done();
		for (k = 0; k < P; ++k) pre[k] = vtx[k] = 0xFFFFFFFFu;

		for (rep = 0; rep < r.reps && ok; ++rep) {
			/* mode 0 = 1x1 scissor (only with FILL), mode 1 = as drawn; mode 1 last, so the
			 * frame ends redrawn whole */
			for (mode = fill ? 0 : 1; mode < 2 && ok; ++mode) {
				const int small = (mode == 0);
				if (small) {
					for (i = 0; i < s_npatch; ++i) put_word(s_patch_addr[i], s_patch_orig[i] & 0xFF000000u);
					writes_done();
				}
				for (k = 0; k < P; ++k) {
					const int cut = (k + 1u < P);
					const unsigned n = cut ? s_mk_list[k] + 1u : s_ncap;
					const unsigned a = cut ? s_sg_addr[s_mk_sg[k]] : 0;
					unsigned t, over;
					int settle = 0;
					unsigned *ptrs[GESAMP_MAX_LISTS];
					if (copy) {   /* fresh copies; the last one ends at the marker */
						for (i = 0; i < n && copy; ++i)
							if (!(ptrs[i] = copy_list(i, (cut && i + 1u == n) ? (int)s_mk_sg[k] : -1, small, keep)))
								copy = 0;
						if (!copy) {   /* a list cannot be moved: should have been seen before; stop */
							r.status = GESAMP_REPLAY_PATCH;
							ok = 0;
							break;
						}
					} else if (cut) {   /* in place: this marker ends the list, FINISH + END */
						put_word(a, (unsigned)CMD_FINISH << 24);
						put_word(a + 4u, (unsigned)CMD_END << 24);
						writes_done();
					}
					TRACE("pass:replay", k | ((unsigned)mode << 8) | (rep << 16), n | ((unsigned)copy << 16));
					t = replay_lists(n, copy ? ptrs : 0, small ? s_prologue : 0, &settle);
					if (!cut && !small) {
						if (rep < 8u) r.full_raw_us[rep] = t;
						read_shadows(r.shadow);
					}
					if (cut && !copy) {   /* back to what the longer prefixes pass through */
						put_word(a, keep ? s_sg_word[s_mk_sg[k]] : NOP_WORD);
						put_word(a + 4u, keep ? s_sg_end[s_mk_sg[k]] : NOP_WORD);
						writes_done();
					}
					if (settle == 1) r.ge_late++;
					if (settle == 2) {
						r.status = GESAMP_REPLAY_RUNAWAY;
						ok = 0;
						break;
					}
					if (t == 0xFFFFFFFFu) {
						r.status = GESAMP_REPLAY_ENQUEUE;
						ok = 0;
						break;
					}
					over = overhead_for(n + (small ? 1u : 0u));
					t = t > over ? t - over : 0;
					if (small) {
						if (t < vtx[k]) vtx[k] = t;
					} else {
						if (t < pre[k]) pre[k] = t;
						if (!cut && t > full_max) full_max = t;
					}
				}
				if (small) {
					for (i = 0; i < s_npatch; ++i) put_word(s_patch_addr[i], s_patch_orig[i]);
					writes_done();
				}
			}
		}
		r.restored = restore_words(fill);
		if (s_ring) ring_close();
		TRACE("pass:restore", ok, r.restored);
		sceGeRestoreContext(&s_ctx_end);
		s_in_replay = 0;
		s_paused = was_paused;

		if (ok && !r.restored) r.status = GESAMP_REPLAY_PATCH;
		if (ok) {
			for (k = 0; k < P; ++k) {
				r.id[k] = k ? s_mk_id[k - 1u] : -1;
				r.prefix_ms[k] = (float)pre[k] / 1000.0f;
				r.pass_ms[k] = r.prefix_ms[k] - (k ? r.prefix_ms[k - 1u] : 0.0f);
				if (fill) {
					const float v0 = k ? (float)vtx[k - 1u] / 1000.0f : 0.0f;
					r.vtx_ms[k] = (float)vtx[k] / 1000.0f - v0;
					r.fill_ms[k] = r.pass_ms[k] - r.vtx_ms[k];
				}
			}
			r.replay_ms = r.prefix_ms[P - 1u];
			r.replay_max_ms = (float)full_max / 1000.0f;
			r.vtx_replay_ms = fill ? (float)vtx[P - 1u] / 1000.0f : 0.0f;
		}
	}
	r.probe_ms = (float)(now_us() - t_probe) / 1000.0f;
	TRACE("pass:done", r.status, r.restored);
	s_pass = r;
}

void gesamp_frame_end(void)
{
	gesamp_counters fe;
	if (!s_frame_open) return;
	s_frame_open = 0;
	gesamp_snapshot(&fe);
	gesamp_diff(&s_fb, &fe, &s_frame_stats);
	if (++s_window_count >= s_cfg.window_frames) {
		gesamp_diff(&s_ws, &fe, &s_window_stats);
		s_window_done_frames = s_window_count;
		s_window_count = 0;
		s_ws = fe;
	}
	if (s_armed) {
		const unsigned frame_us = fe.time_us - s_t_fb;
		if (s_replay_run) run_replay(frame_us);
		if (s_pass_run) run_pass_replay(frame_us);
		s_armed = 0;
		s_replay_run = s_pass_run = 0;
	}
	++s_frame_index;
}
