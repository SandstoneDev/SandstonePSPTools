/* Private interface between gesamp.c, gesamp_wrap.c and sprof.cpp.
 *
 * No weak symbols on purpose: in a PRX build an undefined weak function address is
 * relocated by the module base, so `if (weak_fn)` is true and the call jumps into
 * garbage. The pointers live in gesamp_hooks.o, a dependency-free object that every
 * user pulls in; gesamp_start fills them, gesamp_stop clears them. */
#ifndef SANDSTONE_GESAMP_INTERNAL_H
#define SANDSTONE_GESAMP_INTERNAL_H

#ifdef __cplusplus
extern "C" {
#endif

enum {
	GESAMP_EXPOSE_UPDATE = 0,       /* after sceGeListUpdateStallAddr(qid, stall)        */
	GESAMP_EXPOSE_PRE_ENQUEUE = 1,  /* before sceGeListEnQueue[Head](list, stall, cbid)  */
	GESAMP_EXPOSE_ENQUEUE = 2       /* after it; qid = the return value                  */
};

typedef void (*gesamp_expose_fn)(int kind, int qid, const void *list, const void *stall, int cbid);

typedef struct gesamp_hooks {
	gesamp_expose_fn expose;        /* called by the wraps (gesamp_wrap.c)  */
	int stall_fix;                  /* 1 = pass 29-bit stall pointers        */
	void (*frame_begin)(void);      /* called by sprof                       */
	void (*frame_end)(void);
	void (*note_finish)(void);
	void (*note_signal)(int id);
} gesamp_hooks;

extern volatile gesamp_hooks gesamp_hook;   /* gesamp_hooks.c */

#ifdef __cplusplus
}
#endif

#endif
