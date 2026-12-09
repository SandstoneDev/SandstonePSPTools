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
 * gesamp_request_replay for its rules), and a pass replay probe: prefixes of the
 * frame up to each pass marker are replayed, giving the GE time of each pass and,
 * with a 1x1 scissor, its vertex and fill parts (gesamp_request_pass_replay).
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
	GESAMP_REPLAY_CONTEXT = -8,      /* sceGeSaveContext failed at frame end: replay skipped */
	GESAMP_REPLAY_PATCH = -9,        /* pass replay: > GESAMP_MAX_PATCH scissor words, or a patched
	                                    word did not read back as its original after the probe */
	GESAMP_REPLAY_PASSES = -10,      /* pass replay: more than GESAMP_MAX_PASSES - 1 markers */
	GESAMP_REPLAY_RUNAWAY = -11      /* the GE was still busy 100 ms after a replay's sync returned:
	                                    the queue was reset with sceGeBreak (never seen with the
	                                    signals neutralized; see GESAMP_PASS_KEEP_SIGNALS) */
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
	int copied;              /* 1 = the replay ran copies of the lists (the default), 0 = in place */
	unsigned raw_us;         /* diagnostics: the replay, us, overhead included */
	unsigned shadow[5];      /* diagnostics: sceGeGetCmd CALL, JUMP, BASE, VADDR, PRIM after the replay */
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

/* Copies (since PROFGE b6). Both replay probes run COPIES of the captured top-level lists, each
 * replay at an address no recent replay used: the signals are NOP NOP in the copy, the cut is
 * FINISH + END in the copy, the sceGuGetMemory JUMPs are moved into the copy, and the copy is
 * written through the cache and written back. The application's lists are never changed, except
 * the SCISSOR words of CALLed sub-lists for the fill split. Why: on a PSP-3008 (PROFGE b5) a
 * replay of a list whose words had just been patched in place, at the same address, ran nothing
 * at some list addresses and ignored the cuts at others, while unpatched replays of the same list
 * were fine; the cause (most likely state the GE keeps per address between lists) is not proven.
 * The copies need memory: 8 x the lists' size, 64 KB to 1 MB, from memalign; if that fails, or a
 * list cannot be moved (a JUMP whose BASE must change without a BASE word right before it), the
 * probe falls back to patching in place and says so in `copied`.
 *
 * Pass replay probe: the GE time of each pass, and of its vertex and fill parts.
 *
 * Why: a SIGNAL interrupt fires when the GE command reader FETCHES the SIGNAL, and the
 * reader runs up to ~1.35 ms ahead of the rasterizer (GESAMPV X1/X2). SIGNAL-to-SIGNAL pass
 * times are therefore shifted by up to that much at every pass boundary.
 *
 * Method (prefix replay): arms the NEXT frame like gesamp_request_replay. In gesamp_frame_end
 * the captured lists are walked; every SIGNAL with GU_BEHAVIOR_CONTINUE whose id is in the pass
 * range (gesamp_set_pass_ids), followed by END, in a top-level list (not in a CALLed sub-list)
 * is a pass marker. Segment 0 is everything before the first marker; segment i (i >= 1) starts
 * at marker i-1 and is named by its id (sprof's convention: sceGuSignal at the start of a pass).
 * For k = 1..markers the frame is replayed up to marker k-1 only: that SIGNAL word is replaced
 * IN PLACE by FINISH for the replay (sceGuSignal's END follows it, so the list ends there) and
 * put back right after. The last prefix is the whole frame. Each replay starts from the
 * start-of-frame GE context and is timed with sceGeDrawSync(0), enqueue overhead removed:
 *   prefix_ms[k] = GE time from the frame start to the end of segment k (min of reps)
 *   pass_ms[k]   = prefix_ms[k] - prefix_ms[k-1]
 * In place, not in a copy: libgu lists contain absolute JUMPs over sceGuGetMemory data, so a
 * copy would jump back into the original list. The GE is idle while the word is patched.
 *
 * Fill split (GESAMP_PASS_FILL): every prefix is replayed a second time with a 1x1 scissor
 * (pixel 0,0): a prologue list sets SCISSOR1/2 = 0, and every SCISSOR command in the lists
 * (sub-lists included) is patched to 0 for those replays. Transform, clipping and culling are
 * unchanged; almost no pixel is written.
 *   vtx_ms[k]  = the same difference with the 1x1 scissor (command fetch, vertex fetch,
 *                transform, clip/cull, scissor reject: the GE's vertex side)
 *   fill_ms[k] = pass_ms[k] - vtx_ms[k] (rasterization, texture, blend, depth, writes)
 *
 * Signals: every CONTINUE SIGNAL + END of the lists (sub-lists too) is turned into NOP NOP for
 * the replays, and every word is put back and read back afterwards (up to 3 tries). The replays
 * run without callbacks, so the signals do nothing there, and on a PSP-1000 they broke the cuts
 * (PROFGE b2: CALLed passes plus two signals back to back). The frame replay does the same.
 * After every replay the GE must be idle; if it is still busy 100 ms after its sync returned,
 * the queue is reset with sceGeBreak and the probe stops (GESAMP_REPLAY_RUNAWAY).
 *
 * Rules: those of gesamp_request_replay (closed lists, CONTINUE signals, idempotent frame).
 * Order: in every rep the 1x1 replays run first and the full prefixes last, so the frame ends
 * redrawn whole (the 1x1 replays write only pixel 0,0, with the frame's own value).
 * Cost: (markers + 1) x reps x (1 + FILL) partial frames of GE time, in one gesamp_frame_end.
 * A probe, not a per-frame meter. Differences can be slightly negative for empty segments. */
#define GESAMP_MAX_PASSES  33   /* segments: 32 markers (sprof's 0x7000..0x701F) + segment 0 */
#define GESAMP_MAX_PATCH   64   /* scissor words patched by the fill split */
#define GESAMP_MAX_SIGNALS 128  /* SIGNAL + END pairs neutralized during the replays */

enum {
	GESAMP_PASS_FILL = 1 << 0,
	/* Research only: leave the frame's SIGNALs in the replays (build 1/2 behaviour). On a
	 * PSP-1000, a frame with CALLed passes and two signals back to back then ignored the later
	 * FINISH cuts, and once the GE was still drawing after its sync returned (PROFGE b2). */
	GESAMP_PASS_KEEP_SIGNALS = 1 << 1,
	/* Research only: before every replay, run (untimed) a small list that CALLs a sub-list and
	 * returns, to reset whatever the GE keeps between lists (PROFGE b5, PSP-3008 G5). */
	GESAMP_PASS_FLUSH = 1 << 2,
	/* Research only: patch the captured lists in place, as builds 1-5 did (the default since b6
	 * replays fresh copies). On a PSP-3008 the in-place way replayed nothing at some list
	 * addresses (PROFGE b5). */
	GESAMP_PASS_IN_PLACE = 1 << 3,
	/* Research only: put every copy at the same address (tests whether address reuse is the
	 * trigger). */
	GESAMP_PASS_COPY_SAME = 1 << 4
};

typedef struct gesamp_pass_replay {
	int status;              /* GESAMP_REPLAY_* */
	int context;             /* 1 = start-of-frame context restored before every replay */
	unsigned frame;
	unsigned lists, words;
	unsigned flags;          /* as requested */
	unsigned reps;
	unsigned passes;         /* segments = markers + 1 */
	unsigned patched;        /* scissor words patched (GESAMP_PASS_FILL) */
	unsigned signals;        /* SIGNAL + END pairs turned into NOP NOP for the replays */
	int copied;              /* 1 = the replays ran copies of the lists (the default), 0 = in place */
	unsigned full_raw_us[8]; /* diagnostics: the whole-frame replay of every rep, us, overhead included */
	unsigned shadow[5];      /* diagnostics: sceGeGetCmd CALL, JUMP, BASE, VADDR, PRIM after the last
	                            whole-frame replay (where the GE stopped) */
	unsigned ge_late;        /* replays after which the GE was still busy when its sync returned
	                            (it went idle within 100 ms); 0 expected */
	int restored;            /* 1 = every patched word read back as its original afterwards */
	float frame_ms;          /* wall time of the armed frame (frame_begin..frame_end) */
	float replay_ms;         /* GE time of the whole frame (the last prefix), min of reps */
	float replay_max_ms;     /* ... max of reps (spread = max - min) */
	float vtx_replay_ms;     /* whole frame with the 1x1 scissor */
	float overhead_ms;       /* enqueue + sync of one empty list (subtracted) */
	float probe_ms;          /* wall time of the whole probe (the CPU waits) */
	int id[GESAMP_MAX_PASSES];          /* SIGNAL id starting segment i; -1 for segment 0 */
	float prefix_ms[GESAMP_MAX_PASSES]; /* frame start .. end of segment i */
	float pass_ms[GESAMP_MAX_PASSES];   /* GE time of segment i */
	float vtx_ms[GESAMP_MAX_PASSES];    /* vertex side of segment i (GESAMP_PASS_FILL) */
	float fill_ms[GESAMP_MAX_PASSES];   /* pass_ms - vtx_ms (GESAMP_PASS_FILL) */
} gesamp_pass_replay;

/* reps: replays per prefix, the minimum is kept (0 = 3, at most 8). flags: GESAMP_PASS_*. */
void gesamp_request_pass_replay(unsigned reps, unsigned flags);
const gesamp_pass_replay *gesamp_last_pass_replay(void);
/* SIGNAL ids that mark passes, inclusive (default 0..0xFFFF: every CONTINUE signal).
 * sprof's passes: gesamp_set_pass_ids(0x7000, 0x701F). */
void gesamp_set_pass_ids(unsigned lo, unsigned hi);

/* Diagnostic trace of the replay probes (NULL = off, the default). fn is called from
 * gesamp_frame_end between GE operations, always with the GE idle and every list word in
 * its original state except the cut being described: "overhead", "frame:check" (status,
 * lists), "frame:replay", "frame:done", "pass:check" (status, markers | patches << 16),
 * "pass:replay" (k | mode << 8 | rep << 16, lists; mode 0 = 1x1 scissor), "pass:restore",
 * "pass:done" (status, restored). For crash hunting: fn may write a file (slow). */
typedef void (*gesamp_trace_fn)(const char *what, unsigned a, unsigned b);
void gesamp_set_trace(gesamp_trace_fn fn);

/* Stall-fix switch (testing: 0 = raw libgu stall pointers, firmware never reports STALLING). */
void gesamp_set_stall_fix(int on);

#ifdef __cplusplus
}
#endif

#endif
