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
	/* capture version 3 */
	uint32_t scene_min_frames;      /* sprof_scene / shutdown save a capture only with at least this many frames
	                                   (default 30) */
	uint32_t save_on_shutdown;      /* 1 = sprof_shutdown saves the frames not saved yet (default 1) */
	uint32_t run_header_battery;    /* 1 = battery % and voltage in every capture's run header (default 0: they
	                                   are personal data; never publish a capture that has them) */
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

/* capture version 3 */
/* This frame's GE time, from the port's GE measurement (e.g. gesamp): busy_us = the GE's busy share x the frame,
 * replay_us = an exact replay of the frame's list (0 = none). Called while the frame is open it goes to that frame,
 * between frames to the last recorded one. With it the report splits CPU and GE time even when they overlap (a
 * CPU/GE pipeline): CPU work = frame - GE wait - vblank wait; overlap = CPU work + GE busy - frame. */
void sprof_ge_time(uint32_t busy_us, uint32_t replay_us);
/* A scene change, between frames: saves the previous scene's capture if it has at least scene_min_frames frames
 * (a short scene, a death, a menu still gets its profile), then names the next one. Returns the file number or
 * -1 if nothing was saved. */
int  sprof_scene(const char *name);
/* A line of the run header, in every capture: ARK settings, build flags, anything the port knows (max 2 KB). */
void sprof_note(const char *key, const char *value);
/* GE cause breakdown ("GEDIAG"): the port names its render toggles (no shadows, no translucency, no textures,
 * tiny textures, no fog, a 1-pixel scissor, ...) and gives a function that applies one: flag = -1 restores the
 * normal rendering, 0..n-1 turns that one toggle on (the others off). sprof2 runs baseline, toggle 0, baseline,
 * toggle 1, ... (frames_per_step frames each) `rounds` times, calling apply between frames, and tags every frame
 * with its step; feed the GE time with sprof_ge_time. `summary` gives each toggle's GE delta against the
 * neighbouring baselines; a 1-pixel scissor's delta estimates the fill (pixel) share of the GE time. */
int  sprof_gediag_start(const char *const *names, uint32_t n, uint32_t frames_per_step, uint32_t rounds,
                        void (*apply)(int flag, void *user), void *user);
int  sprof_gediag_running(void);

/* crash-safe session log and watchdog file (optional: sprof2_log.c, user mode). Lines go to RAM; sprof_log_tick,
 * called BETWEEN frames, appends them with one open / write / close every reopen_ms (so the file's size in the
 * FAT is right if the program hangs) and rewrites the watchdog file every watch_ms (time, frame, phase, last line).
 * busy() = 1 (e.g. USB mode) postpones every write. */
int  sprof_log_open(const char *path, const char *watch_path, uint32_t reopen_ms, uint32_t watch_ms);
void sprof_log_set_busy(int (*busy)(void));
void sprof_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void sprof_log_tick(uint32_t frame, const char *phase);
int  sprof_log_flush(void);
void sprof_log_close(void);
int  sprof__io_begin_own(void);
void sprof__io_end_own(int marked);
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

/* ------------------------------------------------------------------ hardware counters (optional: sprof2_hw.c)
 * The ALLEGREX counter block read from user mode through the window of write-table item K3 (SandstonePSPTools
 * docs/PROFILER_V2_KERNEL_WRITE_TABLE.md). Link sprof2_hw.c and -lpspkubridge (ARK) to use it; without them
 * nothing here is called and sprof2 has no kernel dependency. Counter words (pspsdk order, checked on a PSP-1000
 * and a PSP-3008): 1 systemck, 2 cpuck, 3 internal, 4 memory stall, 8 bus, 9 uncached load, 10 uncached store,
 * 11 cached load, 12 cached store, 13 I-miss, 14 D-miss, 15 D-writeback, 17 FPU, 18 VFPU. */
#define SPROF_HW_WORD(n)      (1u << (n))
#define SPROF_HW_FRAME_DEFAULT (SPROF_HW_WORD(2) | SPROF_HW_WORD(4) | SPROF_HW_WORD(8) | SPROF_HW_WORD(9) | \
                               SPROF_HW_WORD(11) | SPROF_HW_WORD(13) | SPROF_HW_WORD(14) | SPROF_HW_WORD(15))
#define SPROF_HW_ZONE_DEFAULT  (SPROF_HW_WORD(2) | SPROF_HW_WORD(4) | SPROF_HW_WORD(14) | SPROF_HW_WORD(13))
enum { SPROF_HW_OFF = 0, SPROF_HW_WINDOW, SPROF_HW_KERNEL /* the kernel-snapshot fallback: removed, old captures only */ };

typedef struct sprof_hw_config {
	uint32_t frame_words;           /* words per frame, at most 8 (default SPROF_HW_FRAME_DEFAULT) */
	uint32_t zone_words;            /* words per zone, at most 4 (default SPROF_HW_ZONE_DEFAULT); 0 = none */
	uint32_t zone_ring;             /* per-zone records kept, default 8192 (20 bytes each) */
	uint32_t power_callback;        /* 1 = own power callback: close before suspend, re-open after resume only if
	                                   the bus register reads 0 (default 1) */
} sprof_hw_config;

void sprof_hw_default_config(sprof_hw_config *c);
int  sprof_hw_attach(const sprof_hw_config *c); /* right after sprof_init, before the first frame; returns the state */
void sprof_hw_close(void);                      /* close the window and stop the counters: call it from your exit
                                                   callback (HOME) too. Idempotent */
int  sprof_hw_state(void);
void sprof_hw_zone_counters(int on);            /* per-zone reads on (default) or off at run time (A/B runs) */

/* internal: what sprof2_hw.c plugs into sprof2.c (all null until sprof_hw_attach) */
typedef struct sprof__hw_ops {
	void (*zone_begin)(uint32_t depth);
	void (*zone_end)(uint32_t depth, uint32_t ev_index, int recorded);
	void (*frame_begin)(void);
	uint32_t (*frame_end)(uint32_t fr_pos, uint32_t zones, int recorded);   /* returns its own cost, ns */
	int (*save)(int fd, uint32_t fr_first, uint32_t fr_last, uint32_t ev0, uint32_t ev1);
	void (*saved)(void);
	void (*shutdown)(void);
} sprof__hw_ops;
void sprof__hw_set(const sprof__hw_ops *ops);
uint32_t sprof__frame_cap(void);
uint32_t sprof__burst(uint32_t hz, uint32_t reps);   /* calibration: reps work units with the sampler at hz (0 = off);
                                                        returns the samples taken, which are discarded */
uint32_t sprof__ev_mark(void);
void sprof__ev_rewind(uint32_t mark);
/* bench support in sprof2_hw.c (PSPBench PROFV2 H4/H6) */
int  sprof_hw__clear_enable(void);                        /* K1-W2 while the window is open: the health check's test */
void sprof_hw__info(uint32_t out[12]);                    /* state, bus reg seen, enable orig, close read-back,
                                                             re-enables, invalid frames, events, c_snap, c_zone,
                                                             c_ksnap (ns), calibration samples, kernel errors */
void sprof_hw__last_frame(uint32_t out[9]);                /* flags, then the frame words */
void sprof_hw__last_zone(uint32_t out[5]);                 /* event index, then the zone words */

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
