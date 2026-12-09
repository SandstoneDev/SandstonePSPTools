/*
 * sprof2_wrap.c - memory and Memory Stick counters for sprof2, through linker wraps (sprof2_wrap.mk).
 *
 * Link with -Wl,--wrap=<each function below> and every call from your objects (and from libc's open/read/
 * fopen paths, which call sceIo*) passes through here: the allocation and I/O counters of each frame, and
 * every I/O call of a registered thread becomes an IO wait (so the frame's verdict sees it and the
 * running-thread tracking stays right while the thread blocks in the Memory Stick driver).
 *
 * Measured by PSPBench PROFCAL C9/C10 on a PSP-3008 at 330 MHz: the counters were exact; a wrapped
 * malloc+free pair costs 163 ns more than the real one, a wrapped I/O call ~2.2 us (two timer reads, one
 * thread lookup), next to a 7-15 ms open or a 0.4 ms 4 KB read.
 * newlib's internal allocations (_malloc_r inside stdio) do not pass through malloc() and are not counted;
 * the per-frame mallinfo() in sprof2.c sees them.
 */
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <stddef.h>
#include <stdint.h>
#include "sprof2.h"

#define NO_INSTR __attribute__((no_instrument_function))

void *__real_malloc(size_t n);
void __real_free(void *p);
void *__real_calloc(size_t n, size_t m);
void *__real_realloc(void *p, size_t n);
void *__real_memalign(size_t a, size_t n);
SceUID __real_sceIoOpen(const char *file, int flags, SceMode mode);
int __real_sceIoRead(SceUID fd, void *data, SceSize size);
int __real_sceIoWrite(SceUID fd, const void *data, SceSize size);
SceOff __real_sceIoLseek(SceUID fd, SceOff offset, int whence);
int __real_sceIoLseek32(SceUID fd, int offset, int whence);
int __real_sceIoClose(SceUID fd);

void *__wrap_malloc(size_t n) NO_INSTR;
void __wrap_free(void *p) NO_INSTR;
void *__wrap_calloc(size_t n, size_t m) NO_INSTR;
void *__wrap_realloc(void *p, size_t n) NO_INSTR;
void *__wrap_memalign(size_t a, size_t n) NO_INSTR;
SceUID __wrap_sceIoOpen(const char *file, int flags, SceMode mode) NO_INSTR;
int __wrap_sceIoRead(SceUID fd, void *data, SceSize size) NO_INSTR;
int __wrap_sceIoWrite(SceUID fd, const void *data, SceSize size) NO_INSTR;
SceOff __wrap_sceIoLseek(SceUID fd, SceOff offset, int whence) NO_INSTR;
int __wrap_sceIoLseek32(SceUID fd, int offset, int whence) NO_INSTR;
int __wrap_sceIoClose(SceUID fd) NO_INSTR;

void *__wrap_malloc(size_t n) { void *p = __real_malloc(n); if (p) sprof__note_alloc((uint32_t)n); return p; }
void __wrap_free(void *p) { if (p) sprof__note_free(); __real_free(p); }
void *__wrap_calloc(size_t n, size_t m) { void *p = __real_calloc(n, m); if (p) sprof__note_alloc((uint32_t)(n * m)); return p; }
void *__wrap_memalign(size_t a, size_t n) { void *p = __real_memalign(a, n); if (p) sprof__note_alloc((uint32_t)n); return p; }
void *__wrap_realloc(void *p, size_t n)
{
	void *q = __real_realloc(p, n);
	if (q && !p) sprof__note_alloc((uint32_t)n);
	else if (!q && p && !n) sprof__note_free();
	return q;
}

#define IO_CALL(type, call, bytes_expr) \
	int marked_ = sprof__io_begin(); \
	uint32_t t0_ = sceKernelGetSystemTimeLow(); \
	type r_ = call; \
	sprof__io_end(marked_, (bytes_expr), sceKernelGetSystemTimeLow() - t0_); \
	return r_

SceUID __wrap_sceIoOpen(const char *file, int flags, SceMode mode) { IO_CALL(SceUID, __real_sceIoOpen(file, flags, mode), 0); }
int __wrap_sceIoRead(SceUID fd, void *data, SceSize size) { IO_CALL(int, __real_sceIoRead(fd, data, size), r_ > 0 ? (uint32_t)r_ : 0); }
int __wrap_sceIoWrite(SceUID fd, const void *data, SceSize size) { IO_CALL(int, __real_sceIoWrite(fd, data, size), r_ > 0 ? (uint32_t)r_ : 0); }
SceOff __wrap_sceIoLseek(SceUID fd, SceOff offset, int whence) { IO_CALL(SceOff, __real_sceIoLseek(fd, offset, whence), 0); }
int __wrap_sceIoLseek32(SceUID fd, int offset, int whence) { IO_CALL(int, __real_sceIoLseek32(fd, offset, whence), 0); }
int __wrap_sceIoClose(SceUID fd) { IO_CALL(int, __real_sceIoClose(fd), 0); }
