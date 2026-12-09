/*
 * sprof2.h - SandstoneProfiler v2 (prototype): one header, one C file (sprof2.c).
 *
 * What it records, all into RAM, written to the Memory Stick only when you ask, between frames:
 *   - frames: begin, list built, GE done, end; vblank count; time spent in marked waits by kind;
 *   - zones on the main thread (static ids, 12-byte events);
 *   - user counters (sum / last / max per frame);
 *   - registered threads: their run clocks per frame, and which of them runs, from wait markers;
 *   - an optional sampler: a VTimer at a randomized period reads the running thread's shadow stack,
 *     kept by -finstrument-functions hooks on the files you choose, and the current zone;
 *   - its own cost: calibrated at init, counted per frame, written into the capture.
 * The host tool (tools/sprof2.py) turns a capture into a Perfetto trace, per-zone statistics with and
 * without the profiler's own cost, a verdict per frame, and a function table from the samples.
 *
 * Every number here was validated on a PSP-3008 by PSPBench PROFCAL builds 1-3 (SandstonePSPTools
 * docs/PROFILER_V2_RESEARCH.md, sections 11a-11c). User mode only.
 *
 * Compile out: -DSPROF_ENABLE=0 turns every macro into nothing; do not link sprof2.c then.
 * Rules:
 *   - call zone macros and frame hooks on the thread that called sprof_init (the main thread);
 *   - wrap every blocking wait of a registered thread in sprof_wait_begin / sprof_wait_end;
 *   - instrument only the files you suspect (-finstrument-functions on them alone): each instrumented
 *     call costs ~49 cycles (one thread) or ~98 (several registered threads);
 *   - save a capture only between frames.
 */
#ifndef SPROF2_H
#define SPROF2_H

#include <stdint.h>

#ifndef SPROF_ENABLE
#define SPROF_ENABLE 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ static descriptions */
typedef struct sprof_zone_def {
	const char *name;
	const char *file;
	int line;
	volatile uint16_t id;           /* assigned at first use; 0xFFFF until then */
} sprof_zone_def;

enum { SPROF_SUM = 0, SPROF_LAST = 1, SPROF_MAX = 2 };
typedef struct sprof_counter_def {
	const char *name;
	int kind;                       /* SPROF_SUM: reset each frame; LAST: last value; MAX: largest in the frame */
	volatile uint16_t id;
} sprof_counter_def;

enum { SPROF_WAIT_GE = 0, SPROF_WAIT_VBLANK, SPROF_WAIT_IO, SPROF_WAIT_OTHER, SPROF_WAIT_KINDS };

typedef struct sprof_config {
	const char *capture_dir;        /* where sprof_capture_save writes profNNN.spr; must exist */
	uint32_t build;                 /* your build number, written into every capture */
	uint32_t event_kb;              /* zone/wait event ring, default 512 KB (43,690 events) */
	uint32_t sample_kb;             /* sample ring, default 256 KB (7,281 samples) */
	uint32_t frames;                /* frame records kept, default 1024 */
	uint32_t sampler_hz;            /* 0 = no sampler; 1000 = the validated default (~2.5% CPU) */
	uint32_t run_clocks;            /* 1 = read registered threads' run clocks each frame (~2.5 us per thread) */
	uint32_t spike_x10;             /* freeze the recorder when a frame exceeds this x 0.1 x the median; 0 = off */
	uint32_t heap_stats;            /* 1 = mallinfo + sceKernelMaxFreeMemSize each frame (~5 us); default 1 */
} sprof_config;

typedef struct sprof_frame_info {
	uint32_t index;
	uint32_t frame_us, build_us, ge_tail_us, present_us;
	uint32_t wait_us[SPROF_WAIT_KINDS];
	uint32_t cpu_active_us;         /* frame - all marked waits */
	uint32_t vblanks;               /* vblank count change over the frame */
	uint32_t prof_us;               /* the profiler's own estimated cost in this frame (sampler at its floor) */
	uint32_t prof_hi_us;            /* the same with each sample at the cache-refill cost of a memory workload */
	uint32_t samples;               /* samples taken in this frame */
	uint32_t samples_on_cpu;        /* ... of which interrupted a running registered thread (these cost frame work) */
	uint32_t allocs, frees, alloc_bytes, io_calls, io_bytes, io_us;   /* with sprof2_wrap linked */
	int verdict;                    /* SPROF_VERDICT_* */
} sprof_frame_info;

enum { SPROF_VERDICT_BALANCED = 0, SPROF_VERDICT_CPU, SPROF_VERDICT_GE, SPROF_VERDICT_PRESENT, SPROF_VERDICT_IO };

/* ------------------------------------------------------------------ API */
void sprof_default_config(sprof_config *c);
int  sprof_init(const sprof_config *c);       /* main thread; calibrates (~0.1 s); 0 = ok */
void sprof_shutdown(void);

void sprof_frame_begin(void);
void sprof_list_built(void);
void sprof_ge_done(void);
void sprof_frame_end(void);

void sprof_zone_begin(sprof_zone_def *z);
void sprof_zone_end(void);
void sprof_count(sprof_counter_def *c, int32_t v);

int  sprof_thread_register(const char *name); /* call from the thread itself; returns its slot (0 = main) */
void sprof_wait_begin(int kind);              /* before a blocking call of a registered thread */
void sprof_wait_end(void);                    /* after it */

void sprof_freeze(void);                      /* stop recording until the next save (keeps what led up to now) */
/* used by sprof2_wrap.c (memory and I/O counters through linker wraps, see sprof2_wrap.mk) */
void sprof__note_alloc(uint32_t bytes);
void sprof__note_free(void);
int  sprof__io_begin(void);
void sprof__io_end(int marked, uint32_t bytes, uint32_t us);
void sprof_sampler_pause(int paused);         /* 1 = stop the sampler's timer, 0 = start it again (A/B runs) */
int  sprof_is_frozen(void);                   /* 1 after sprof_freeze or a spike, until the next save */
int  sprof_capture_save(void);                /* between frames: one open, one write, one close; >= 0 = file number */
const sprof_frame_info *sprof_last_frame(void);
const char *sprof_verdict_name(int v);

/* ------------------------------------------------------------------ macros */
#if SPROF_ENABLE
#define SPROF_ZONE_DEF(var, label)    static sprof_zone_def var = { label, __FILE__, __LINE__, 0xFFFF }
#define SPROF_COUNTER_DEF(var, label, kind) static sprof_counter_def var = { label, kind, 0xFFFF }
#define SPROF_BEGIN(var)              sprof_zone_begin(&(var))
#define SPROF_END()                   sprof_zone_end()
#define SPROF_ZONE(var)               for (int sprof_once_ = (sprof_zone_begin(&(var)), 1); sprof_once_; \
                                           sprof_once_ = (sprof_zone_end(), 0))
#define SPROF_COUNT(var, v)           sprof_count(&(var), (int32_t)(v))
#define SPROF_WAIT_BEGIN(kind)        sprof_wait_begin(kind)
#define SPROF_WAIT_END()              sprof_wait_end()
#define SPROF_FRAME_BEGIN()           sprof_frame_begin()
#define SPROF_LIST_BUILT()            sprof_list_built()
#define SPROF_GE_DONE()               sprof_ge_done()
#define SPROF_FRAME_END()             sprof_frame_end()
#else
#define SPROF_ZONE_DEF(var, label)    typedef int sprof_unused_##var
#define SPROF_COUNTER_DEF(var, label, kind) typedef int sprof_unused_##var
#define SPROF_BEGIN(var)              ((void)0)
#define SPROF_END()                   ((void)0)
#define SPROF_ZONE(var)
#define SPROF_COUNT(var, v)           ((void)0)
#define SPROF_WAIT_BEGIN(kind)        ((void)0)
#define SPROF_WAIT_END()              ((void)0)
#define SPROF_FRAME_BEGIN()           ((void)0)
#define SPROF_LIST_BUILT()            ((void)0)
#define SPROF_GE_DONE()               ((void)0)
#define SPROF_FRAME_END()             ((void)0)
#endif

#ifdef __cplusplus
}
#if SPROF_ENABLE
struct SprofScope {
	explicit SprofScope(sprof_zone_def &z) { sprof_zone_begin(&z); }
	~SprofScope() { sprof_zone_end(); }
	SprofScope(const SprofScope &) = delete;
	SprofScope &operator=(const SprofScope &) = delete;
};
#define SPROF_SCOPE(var) SprofScope sprof_scope_##var(var)
#else
#define SPROF_SCOPE(var)
#endif
#endif

#endif
