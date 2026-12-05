/*
 * gesamp - user-mode GE load sampler for SandstoneProfiler (optional module).
 *
 * The PSP has no hardware GE-utilization counter (not in the devkit profiler.h,
 * not in ProDG Tuner, not in uOFW). gesamp derives GE load from what user mode
 * can see:
 *
 *  (a) a sampler thread polls sceGeDrawSync(1): 2 = DRAWING (the command front
 *      end is ahead of the stall address), 3 = STALLING (the front end waits at
 *      the stall address), 0 = done. While the GE is busy it reads
 *      sceGeGetCmd(BASE/VADDR) to attribute the sample to a registered mesh.
 *  (b) the stall-address wraps (gesamp_wrap.c) time-stamp every CPU "exposure"
 *      of new commands and remember the last PRIM/VADDR exposed. The GU FINISH
 *      and SIGNAL callbacks (forwarded by sprof, or by the app) give the time
 *      the GE needed after the last exposed primitive ("drain").
 *  (c) when the front end is STALLING, the PRIM/VADDR command shadows
 *      (sceGeGetCmd(4) / (1)) tell whether the GE is still behind the last
 *      exposed draw. If it is not, the sample counts as busy only while the
 *      time since the last exposed primitive is shorter than the drain.
 *
 * Estimators reported side by side (all % of samples):
 *   fe   = drawing                               (front end only; reads ~0 when CPU-starved)
 *   sh   = fe + stalled-but-behind               (command shadows)
 *   shd  = sh + stalled-and-young                (shadows + drain model) = busy_pct
 *   ub   = 100 - done                            (upper bound: any list active)
 * plus an optional replay probe: the frame's display lists are replayed once
 * with no CPU in the loop and timed (exact GE cost of the frame, see
 * gesamp_request_replay for its rules).
 *
 * Hardware verdict (PSP-3008, GESAMPV builds 1+2, 2026-12-05; docs/gesamp.md):
 *   replay probe  within +0.15..+0.91 points of truth in 9 starved/fill-bound/mixed cases;
 *   fe            exact when the GE is the bottleneck (idle 0, saturated 99.9, duty -1.8);
 *   sh / shd      WRONG (93.6 vs 14.8, 92.4 vs 46.5): kept for research only;
 *   attribution   follows the command front end, which runs up to ~1.35 ms ahead of
 *                 the rasterizer: right for geometry-bound draws, wrong for fill-bound;
 *   cost          ~23 us of CPU per sample (2.2% at the 1 kHz default), GE unaffected.
 *
 * Build: link libsprof.a and add the wraps to LDFLAGS (profiler/gesamp.mk):
 *   -Wl,--wrap=sceGeListUpdateStallAddr -Wl,--wrap=sceGeListEnQueue
 *   -Wl,--wrap=sceGeListEnQueueHead -Wl,-u,__wrap_sceGeListUpdateStallAddr
 * Without the wraps the firmware never reports STALLING for libgu lists (raw
 * uncached stall pointer vs 29-bit LISTADDR, uOFW ge.c sceGeDrawSync), so a
 * CPU-starved GE reads as 100% drawing. gesamp_status() tells which case you are in.
 *
 * Validation: examples/gesamp-validate (GESAMPV). Only numbers from a PSP count:
 * PPSSPP returns 3 (STALLING) from sceGeDrawSync(1) for any active list.
 */
#ifndef SANDSTONE_GESAMP_H
#define SANDSTONE_GESAMP_H

#ifdef __cplusplus
extern "C" {
#endif

#define GESAMP_MAX_RANGES   64
#define GESAMP_AGE_BUCKETS  12   /* age since last PRIM exposure: <8,<16,..,<8192 us, >=8192 */
#define GESAMP_MAX_LISTS    8    /* display lists per frame the replay probe can capture */

typedef struct gesamp_config {
	int priority;            /* sampler thread priority; default 0x11 (above a 0x20 main thread) */
	unsigned period_us;      /* sceKernelDelayThread between samples; default 1000 (~1 kHz).
	                            Each sample costs ~23 us of CPU on a PSP-3008 (two context
	                            switches + timer), i.e. 2.2% at 1000 us, 10.7% at <= 200 us (PSP-3008). */
	unsigned stack_size;     /* default 0x1000 */
	int attribution;         /* 1 = read BASE+VADDR shadows on busy samples (mesh attribution).
	                            Default 0: the shadows follow the command front end, right only
	                            for geometry-bound draws (docs/gesamp.md) */
	int classify_stalls;     /* 1 = read PRIM/VADDR shadows + drain model on STALLING samples.
	                            Default 0: sh/shd were wrong on hardware (research only) */
	unsigned window_frames;  /* frames per window for gesamp_window_stats(); default 60 */
	unsigned replay_every;   /* run the replay probe every N frames (0 = only on request) */
} gesamp_config;

/* Fill with defaults (the values validated on hardware). */
void gesamp_default_config(gesamp_config *config);

/* Monotonic counters (written by the sampler thread). Diff two snapshots for any span. */
typedef struct gesamp_counters {
	unsigned time_us;        /* sceKernelGetSystemTimeLow at snapshot */
	unsigned samples;
	unsigned drawing;        /* state 2 */
	unsigned stall_behind;   /* state 3, PRIM or VADDR shadow differs from the last exposed draw */
	unsigned stall_young;    /* state 3, caught up, age since last PRIM exposure < drain */
	unsigned stall_old;      /* state 3, caught up, older than drain (GE judged idle) */
	unsigned done;           /* state 0 */
	unsigned queued;         /* state 1 */
	unsigned paused;         /* state 4 */
	unsigned errors;         /* anything else */
	unsigned age_hist[GESAMP_AGE_BUCKETS];   /* STALLING caught-up samples by age */
	unsigned range[GESAMP_MAX_RANGES + 1];   /* busy samples per range; [GESAMP_MAX_RANGES] = other */
	unsigned busy_attributed;
	unsigned exposures;      /* stall updates seen by the wraps */
	unsigned prim_exposures; /* ... that ended with a PRIM/BEZIER/SPLINE/CALL */
	unsigned drain_obs;      /* uncensored drain observations (FINISH/SIGNAL while GE busy) */
	unsigned drain_censored; /* FINISH/SIGNAL arrived with the GE already idle */
	unsigned body_us;        /* sampler body time, every 16th sample */
	unsigned body_n;
	unsigned wrap_us;        /* exposure hook time, every 16th call */
	unsigned wrap_n;
} gesamp_counters;

typedef struct gesamp_stats {
	float elapsed_ms;
	unsigned samples;
	float rate_khz;
	float drawing_pct, stalling_pct, done_pct, queued_pct;
	float fe_pct;            /* drawing: command front end busy (= busy_pct) */
	float sh_pct;            /* EXPERIMENTAL, wrong on hardware: see docs/gesamp.md */
	float shd_pct;           /* EXPERIMENTAL, wrong on hardware: see docs/gesamp.md */
	float ub_pct;            /* 100 - done: a list is active (upper bound) */
	float busy_pct;          /* = fe_pct. Exact for GE-bound / baked lists; reads ~0 when the
	                            CPU starves the GE. For the true GE cost use the replay probe. */
	float busy_ms;           /* busy_pct * elapsed */
	float drain_us;          /* drain estimate in use at the end of the span */
	unsigned drain_obs, drain_censored;
	unsigned exposures, prim_exposures;
	float sample_cost_us;    /* mean sampler body time (syscalls only, no context switch) */
	float sampler_cpu_pct;   /* sample_cost_us * rate */
	float wrap_cost_us;      /* mean exposure-hook time per stall update */
	unsigned age_hist[GESAMP_AGE_BUCKETS];
	unsigned range[GESAMP_MAX_RANGES + 1];
	unsigned busy_attributed;
} gesamp_stats;

typedef struct gesamp_top_entry {
	const char *name;        /* NULL = "other" (busy samples outside every range) */
	unsigned samples;
	float pct;               /* % of attributed busy samples */
	float ms_per_frame;      /* pct * window busy_ms / frames */
} gesamp_top_entry;

/* Replay probe result codes. */
enum {
	GESAMP_REPLAY_NONE = 0,
	GESAMP_REPLAY_OK = 1,
	GESAMP_REPLAY_NO_LISTS = -1,     /* nothing was enqueued in the armed frame */
	GESAMP_REPLAY_NOT_CLOSED = -2,   /* a list did not end with FINISH, END */
	GESAMP_REPLAY_UNSAFE = -3,       /* non-CONTINUE SIGNAL (also in CALLed lists), jump out of the list */
	GESAMP_REPLAY_TOO_MANY = -4,     /* > GESAMP_MAX_LISTS lists */
	GESAMP_REPLAY_ENQUEUE = -5,      /* sceGeListEnQueue failed */
	GESAMP_REPLAY_BUSY = -6,         /* GE not idle at gesamp_frame_end */
	GESAMP_REPLAY_NO_WRAPS = -7,     /* no exposure seen from the wraps: lists cannot be captured */
	GESAMP_REPLAY_CONTEXT = -8       /* sceGeSaveContext failed at frame end: replay skipped */
};

typedef struct gesamp_replay {
	int status;
	int context;             /* 1 = start-of-frame GE context restored before replay */
	unsigned lists;
	unsigned words;          /* command words scanned */
	float replay_ms;         /* GE time of the replayed frame, enqueue overhead removed */
	float overhead_ms;       /* enqueue+sync of an empty list */
	float frame_ms;          /* wall time of the armed frame (frame_begin..frame_end) */
	float pct;               /* replay_ms / frame_ms */
	unsigned frame;          /* frame index of the measurement */
} gesamp_replay;

/* Status bits (gesamp_status). Each failure mode has its own bit. */
enum {
	GESAMP_ST_RUNNING      = 1 << 0,  /* sampler thread started */
	GESAMP_ST_WRAPS        = 1 << 1,  /* the wraps called the exposure hook: stall fix linked */
	GESAMP_ST_STALL_SEEN   = 1 << 2,  /* at least one STALLING sample (stall fix works) */
	GESAMP_ST_EXPOSURES    = 1 << 3,  /* the wraps reported at least one exposure */
	GESAMP_ST_FINISH_SEEN  = 1 << 4,  /* gesamp_note_finish was called */
	GESAMP_ST_SIGNAL_SEEN  = 1 << 5,  /* gesamp_note_signal was called */
	GESAMP_ST_DRAIN_VALID  = 1 << 6,  /* at least one uncensored drain observation */
	GESAMP_ST_THREAD_FAIL  = 1 << 7   /* sceKernelCreateThread/StartThread failed */
};

/* Start/stop the sampler thread. Returns 1 on success. Call after sceGuInit. */
int gesamp_start(const gesamp_config *config);
void gesamp_stop(void);
unsigned gesamp_status(void);

/* Pause/resume counting without stopping the thread (e.g. around loading screens). */
void gesamp_set_active(int active);

/* Frame hooks. sprof calls them from beginFrame/geDone automatically when gesamp is
 * linked. Without sprof: frame_begin before the frame's first sceGuStart, frame_end
 * after the frame's GE sync and before presenting (the replay probe runs there). */
void gesamp_frame_begin(void);
void gesamp_frame_end(void);

/* GE callback forwards (interrupt-safe). sprof forwards its FINISH and SIGNAL callbacks.
 * Without sprof, call from your own GU_CALLBACK_FINISH / GU_CALLBACK_SIGNAL handlers. */
void gesamp_note_finish(void);
void gesamp_note_signal(int id);

/* Mesh address ranges for attribution. Names must outlive the module. Returns the
 * range index or -1. Addresses may be cached, uncached or VRAM pointers. */
int gesamp_add_range(const void *start, unsigned size, const char *name);
void gesamp_clear_ranges(void);
unsigned gesamp_range_count(void);
const char *gesamp_range_name(unsigned index);

/* Counters and statistics. */
void gesamp_snapshot(gesamp_counters *out);
void gesamp_diff(const gesamp_counters *begin, const gesamp_counters *end, gesamp_stats *out);
const gesamp_stats *gesamp_frame_stats(void);    /* last frame (frame_begin..frame_end) */
const gesamp_stats *gesamp_window_stats(void);   /* last completed window of window_frames */
unsigned gesamp_window_frames(void);             /* frames in that window */

/* Top-N ranges of the last window by busy samples. Returns the number written. */
int gesamp_top(gesamp_top_entry *out, int n);

/* Drain estimate control (testing). us = 0 returns to the measured estimate.
 * reset forgets the measured estimate (e.g. between unrelated workloads). */
void gesamp_force_drain_us(unsigned us);
void gesamp_reset_drain(void);

/* Replay probe. Arms the NEXT frame: its lists are captured by the wraps and replayed
 * once in gesamp_frame_end with the start-of-frame GE context restored, with no CPU in
 * the loop, timed by sceGeDrawSync(0). Rules: lists must be closed with sceGuFinish;
 * signals must be GU_BEHAVIOR_CONTINUE (replayed without callbacks); the frame must
 * be idempotent when drawn twice into the same buffers (it clears first, no
 * accumulating blend onto an uncleared target). Adds the frame's GE time once. */
void gesamp_request_replay(void);
const gesamp_replay *gesamp_last_replay(void);

/* Stall-fix switch (testing: 0 = raw libgu stall pointers, firmware never reports STALLING). */
void gesamp_set_stall_fix(int on);

#ifdef __cplusplus
}
#endif

#endif
