/* SPDX-License-Identifier: MIT  (Copyright (c) 2026 SandstoneDev; also published under MIT in PSPBench) */
/*
 * pspmem - hand out every kind of memory a user-mode PSP program can get, safely.
 *
 * Part of SandstonePSPTools; see LICENSE and NOTICE. First written by the same author for MEMMAP in
 * PSPBench (MIT, https://github.com/SandstoneDev/PSPBench) and verified there by MEMMAP build 4 on a
 * PSP-3008 (fw 6.61, ARK). User mode only, no kernel code. Guide: docs/pspmem.md.
 *
 * NEVER call sceKernelAllocPartitionMemory(5, ...) in a program that uses system dialogs, not even
 * for a block it frees at once: on a PSP-3008 every sceUtility dialog of that launch then stays in
 * INIT until the program exits. pspmem reaches partition 5 only through the volatile lock.
 *
 * Kinds:
 *   PSPMEM_HEAP      the newlib heap (memalign / free), as usual
 *   PSPMEM_VOLATILE  the 4 MB "volatile" block (sceKernelVolatileMemTryLock). The kernel needs it back
 *                    to suspend the PSP (it saves the GE eDRAM there), and the system dialogs
 *                    (savedata, OSK, message) need it while they run. Its CONTENTS ARE LOST every
 *                    time it is given back. See "volatile rules" below.
 *   PSPMEM_SCRATCH   the 16 KB scratchpad at 0x00010000 (opt-in: PSPMEM_USE_SCRATCH). The kernel
 *                    keeps its contents over a suspend (uOFW power); nothing else in a game uses it.
 *   PSPMEM_VRAM      the part of the GE's eDRAM above the program's frame buffers
 *                    (pspmem_config.vram_reserved bytes from 0x04000000 stay the program's own).
 *
 * ============================== VOLATILE MEMORY IS A CACHE ==============================
 * Put only data there that you can DROP and REBUILD: decoded audio, a texture or level cache,
 * scratch buffers. NEVER the only copy of game state, save data or anything the player made.
 * The library gives the block back by itself before every sleep, and you give it back before
 * every system dialog; each time, everything in it is gone (the kernel writes over it).
 * =========================================================================================
 *
 * Volatile rules:
 *   1. Call pspmem_poll() ONCE PER FRAME (required). It notices a sleep request (the POWER switch
 *      slid, a forced low-battery suspend, scePowerRequestSuspend), gives the block back at once,
 *      and takes it back with TryLock (never the blocking Lock) only when the request is over:
 *      after the resume, or when the request was cancelled without a sleep. It returns the
 *      PSPMEM_EV_* bits of what happened since the last call, and calls pspmem_config.notify with
 *      the same bits (in your thread, never in the power callback's).
 *      A power callback in the library's own thread also gives the block back (second line of
 *      defence, for a frame that takes long), but only pspmem_poll() ever takes it back.
 *   2. Wrap every access in pspmem_volatile_enter() / pspmem_volatile_leave(); keep it short (a
 *      suspend waits until you leave). enter() returns < 0 when the block is not held: skip the
 *      work or use a fallback. Do not nest enter() calls.
 *   3. On PSPMEM_EV_REGAINED (or whenever pspmem_volatile_generation() differs from the value you
 *      saw when you filled the block) the contents are garbage: rebuild what you need.
 *   4. System dialogs (sceUtility*InitStart: savedata, OSK, message, netconf...):
 *          pspmem_dialog_begin();     BEFORE the InitStart
 *          ... run the dialog until its status is back to NONE ...
 *          pspmem_dialog_end();       after it closed: TryLock now; if the dialog still holds the
 *                                     block for a moment, pspmem_poll() retries
 *      Blocks stay allocated (same addresses), only their contents are gone.
 *
 * Every pointer comes back 16-byte aligned at least (DMA and VFPU friendly). VRAM pointers are
 * cached-alias addresses (0x04xxxxxx); the GE wants (p - 0x04000000), CPU writes need a writeback.
 */
#ifndef PSPMEM_H
#define PSPMEM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	PSPMEM_HEAP = 0,
	PSPMEM_VOLATILE,
	PSPMEM_SCRATCH,
	PSPMEM_VRAM,
	PSPMEM_KINDS
} pspmem_kind;

/* pspmem_config.flags */
#define PSPMEM_USE_SCRATCH   0x1u   /* hand out the scratchpad (off by default) */
#define PSPMEM_NO_VOLATILE   0x2u   /* do not lock the volatile block at all */
#define PSPMEM_NO_SUSPEND_CB 0x4u   /* no power callback: pspmem_poll() alone gives the block back */

/* event bits: returned by pspmem_poll() and passed to pspmem_config.notify */
#define PSPMEM_EV_LOST        0x1u  /* the volatile block was given back: its contents are gone */
#define PSPMEM_EV_REGAINED    0x2u  /* the block is held again: rebuild what you keep there */
#define PSPMEM_EV_SUSPEND_REQ 0x4u  /* a sleep / standby request is pending right now */
#define PSPMEM_EV_RESUMED     0x8u  /* the PSP woke up from sleep since the last poll */

typedef void (*pspmem_notify_fn)(uint32_t events, void *arg);

typedef struct {
	uint32_t flags;
	uint32_t vram_reserved;    /* bytes from the start of VRAM the program keeps (frame buffers, depth); 0 = 0xCC000 */
	uint32_t vram_size;        /* 0 = sceGeEdramGetSize() */
	pspmem_notify_fn notify;   /* optional: called from pspmem_poll() (your thread) when events happen */
	void *notify_arg;
} pspmem_config;

/* where the volatile block is now (pspmem_volatile_state) */
typedef enum {
	PSPMEM_VOL_HELD = 0,       /* held: enter() works */
	PSPMEM_VOL_LOST_SUSPEND,   /* given back for a sleep request; pspmem_poll() takes it back after it */
	PSPMEM_VOL_LOST_DIALOG,    /* given back by pspmem_dialog_begin(); waiting for pspmem_dialog_end() */
	PSPMEM_VOL_RELEASED,       /* given back by pspmem_volatile_release(); waiting for reacquire() */
	PSPMEM_VOL_RETRY,          /* wanted, but TryLock failed (someone else holds it); pspmem_poll() retries */
	PSPMEM_VOL_UNAVAILABLE     /* PSPMEM_NO_VOLATILE, or not initialised */
} pspmem_vol_state;

typedef struct {
	uint32_t suspends;         /* the block was given back for a sleep / standby request */
	uint32_t resumes;          /* RESUME_COMPLETE callbacks */
	uint32_t relocks;          /* taken back (after a sleep, a dialog or reacquire) */
	uint32_t relock_failures;  /* TryLock attempts that failed (someone else held it) */
	uint32_t last_power_flags; /* the last power callback argument */
	uint32_t callbacks;        /* power callbacks received */
} pspmem_stats;

/* A small history of what the volatile logic did, for logs and debugging (pspmem_trace_read). */
enum {
	PSPMEM_TR_CALLBACK = 1,    /* value: the power callback argument (PSP_POWER_CB_* bits) */
	PSPMEM_TR_REQUEST,         /* value: bit 0 scePowerIsRequest, bit 1 scePowerIsSuspendRequired (each change) */
	PSPMEM_TR_RELEASE,         /* value: the unlock rc; reason: PSPMEM_WHY_* */
	PSPMEM_TR_RELOCK,          /* value: the TryLock rc; reason: PSPMEM_WHY_* of the release it ends */
	PSPMEM_TR_DIALOG_BEGIN,
	PSPMEM_TR_DIALOG_END
};
enum {
	PSPMEM_WHY_NONE = 0,
	PSPMEM_WHY_POLL,           /* pspmem_poll() saw a sleep request */
	PSPMEM_WHY_CALLBACK,       /* the power callback (POWER switch, SUSPENDING, STANDBY) */
	PSPMEM_WHY_DIALOG,         /* pspmem_dialog_begin() */
	PSPMEM_WHY_APP,            /* pspmem_volatile_release() */
	PSPMEM_WHY_SHUTDOWN
};
typedef struct {
	uint32_t t_us;             /* sceKernelGetSystemTimeLow() */
	uint16_t what;             /* PSPMEM_TR_* */
	uint16_t reason;           /* PSPMEM_WHY_* */
	int32_t value;
} pspmem_trace;

/* Sets up the arenas, locks the volatile block if it is free (TryLock: never waits for it),
 * registers the power callback. NULL = defaults. Returns 0, or < 0 if called twice. */
int pspmem_init(const pspmem_config *cfg);

/* ONCE PER FRAME. Returns PSPMEM_EV_* bits (0 = nothing happened). */
uint32_t pspmem_poll(void);

/* align: 0 = 16; any power of two. NULL when the kind is not available or full. VOLATILE blocks
 * can be allocated while the block is not held (bookkeeping only): touch them inside enter/leave. */
void *pspmem_alloc(pspmem_kind kind, uint32_t size, uint32_t align);
void pspmem_free(void *p);                 /* any pointer from pspmem_alloc, or NULL */

uint32_t pspmem_free_bytes(pspmem_kind kind);
uint32_t pspmem_largest(pspmem_kind kind);
int pspmem_kind_of(const void *p);        /* the kind a pointer belongs to, -1 if none (heap pointers: HEAP) */

int pspmem_volatile_enter(void);           /* 0 = held, you may touch VOLATILE blocks until leave() */
void pspmem_volatile_leave(void);
uint32_t pspmem_volatile_generation(void); /* changes every time the contents were lost */
int pspmem_volatile_held(void);
pspmem_vol_state pspmem_volatile_state(void);

int pspmem_dialog_begin(void);             /* before sceUtility*InitStart; returns the unlock rc (0 also when not held) */
int pspmem_dialog_end(void);               /* after the dialog is back to NONE; returns the TryLock rc */

int pspmem_volatile_release(void);         /* give the block back until reacquire(); returns the unlock rc */
int pspmem_volatile_reacquire(void);       /* TryLock again; 0 = held (if not, pspmem_poll() retries) */

void pspmem_get_stats(pspmem_stats *out);
int pspmem_trace_read(pspmem_trace *out, int max);   /* entries since the last call (one reader); returns the count */
int pspmem_report(char *buf, int len);     /* one line per kind; returns the length */
void pspmem_shutdown(void);                /* unlocks, removes the callback; blocks become invalid */

#ifdef __cplusplus
}
#endif

#endif
