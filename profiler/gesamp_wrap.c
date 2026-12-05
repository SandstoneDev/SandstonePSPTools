/*
 * gesamp_wrap.c - linker wraps for the GE stall address (part of the gesamp module).
 *
 * Firmware quirk (found 2026-12-05, GEBENCH build 4/5 on a PSP-3008 + uOFW
 * src/kd/ge/stall.S, ge.c sceGeDrawSync/sceGeListSync): ge.prx writes the stall
 * address to HW_GE_STALLADDR masked to 29 bits, but keeps the caller's value RAW in
 * dl->stall, and sceGeDrawSync(1)/sceGeListSync(id,1) report STALLING only when
 * dl->stall == HW_GE_LISTADDR. pspsdk libgu passes the UNCACHED list pointer
 * (|0x40000000), so STALLING is never reported. Passing the 29-bit form has the same
 * hardware effect. Measured: CPU-starved list, raw = 100% drawing / 0% stalling,
 * fixed = 0% drawing / 99.8% stalling.
 *
 * Link with (see gesamp.mk):
 *   -Wl,--wrap=sceGeListUpdateStallAddr -Wl,--wrap=sceGeListEnQueue
 *   -Wl,--wrap=sceGeListEnQueueHead -Wl,-u,__wrap_sceGeListUpdateStallAddr
 * The -u pulls this object out of libsprof.a even though libgu comes later on the
 * link line. Without --wrap, do not force this object in: __real_* would be undefined.
 *
 * Besides the fix, the wraps report every exposure (stall update / enqueue) to
 * gesamp.c through gesamp_hook.expose. With no hook installed they cost one load + branch.
 */
#include <pspge.h>

#include "gesamp_internal.h"

int __real_sceGeListUpdateStallAddr(int qid, void *stall);
int __real_sceGeListEnQueue(const void *list, void *stall, int cbid, PspGeListArgs *arg);
int __real_sceGeListEnQueueHead(const void *list, void *stall, int cbid, PspGeListArgs *arg);
int __wrap_sceGeListUpdateStallAddr(int qid, void *stall);
int __wrap_sceGeListEnQueue(const void *list, void *stall, int cbid, PspGeListArgs *arg);
int __wrap_sceGeListEnQueueHead(const void *list, void *stall, int cbid, PspGeListArgs *arg);

static inline void *stall_mask(void *stall)
{
	return (gesamp_hook.stall_fix && stall) ? (void *)((unsigned)stall & 0x1FFFFFFFu) : stall;
}

int __wrap_sceGeListUpdateStallAddr(int qid, void *stall)
{
	/* The hook runs BEFORE the real call: if the GE is idle it executes the exposed
	 * commands at once, and a FINISH/SIGNAL interrupt can fire inside the real call,
	 * before any post-hook (measured on a PSP-3008, GESAMPV build 1). */
	const gesamp_expose_fn hook = gesamp_hook.expose;
	if (hook) hook(GESAMP_EXPOSE_UPDATE, qid, 0, stall, 0);
	return __real_sceGeListUpdateStallAddr(qid, stall_mask(stall));
}

int __wrap_sceGeListEnQueue(const void *list, void *stall, int cbid, PspGeListArgs *arg)
{
	gesamp_expose_fn hook = gesamp_hook.expose;
	if (hook) hook(GESAMP_EXPOSE_PRE_ENQUEUE, -1, list, stall, cbid);
	const int ret = __real_sceGeListEnQueue(list, stall_mask(stall), cbid, arg);
	hook = gesamp_hook.expose;
	if (hook) hook(GESAMP_EXPOSE_ENQUEUE, ret, list, stall, cbid);
	return ret;
}

int __wrap_sceGeListEnQueueHead(const void *list, void *stall, int cbid, PspGeListArgs *arg)
{
	gesamp_expose_fn hook = gesamp_hook.expose;
	if (hook) hook(GESAMP_EXPOSE_PRE_ENQUEUE, -1, list, stall, cbid);
	const int ret = __real_sceGeListEnQueueHead(list, stall_mask(stall), cbid, arg);
	hook = gesamp_hook.expose;
	if (hook) hook(GESAMP_EXPOSE_ENQUEUE, ret, list, stall, cbid);
	return ret;
}
