/*
 * sprof2_log.c - a session log that survives a hang, and a watchdog file. Optional, user mode, no kernel.
 *
 * Why: a file kept open on the Memory Stick has its size in the FAT updated only when it is closed. If the
 * program hangs or the console powers off, everything written since the open is lost - exactly the lines that
 * would explain the hang (a large port lost its hang evidence this way). So:
 *   - lines go into a RAM buffer;
 *   - sprof_log_tick(), called by the port BETWEEN frames, appends the buffer to the file with one open / write /
 *     close every reopen_ms (default 2000 ms), or earlier when the buffer is three quarters full;
 *   - every watch_ms (default 1000 ms) it rewrites the small watchdog file (WATCH.TXT pattern): time, frame,
 *     the phase the port names, and the last log line. After a hang the watchdog says where the program was;
 *   - while the port says the Memory Stick is busy for something else (USB mode: busy() returns 1) nothing is
 *     written; the lines wait in RAM.
 * Never call sprof_log_tick() inside a frame or from an interrupt. Lines logged meanwhile are only buffered.
 * The writes are the profiler's own: they are not counted as the game's I/O by sprof2_wrap.c.
 */
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "sprof2.h"

#define LOG_BUF (32 * 1024)

static struct {
	int open;
	char path[256], watch[256];
	uint32_t reopen_ms, watch_ms;
	char buf[LOG_BUF];
	uint32_t len, dropped, writes, failures;
	uint32_t t_flush, t_watch;
	char last[160];
	int (*busy)(void);
} L;

static uint32_t now_ms(void) { return sceKernelGetSystemTimeLow() / 1000u; }

int sprof_log_open(const char *path, const char *watch_path, uint32_t reopen_ms, uint32_t watch_ms)
{
	memset(&L, 0, sizeof L);
	if (!path) return -1;
	snprintf(L.path, sizeof L.path, "%s", path);
	if (watch_path) snprintf(L.watch, sizeof L.watch, "%s", watch_path);
	L.reopen_ms = reopen_ms ? reopen_ms : 2000u;
	L.watch_ms = watch_ms ? watch_ms : 1000u;
	L.t_flush = L.t_watch = now_ms();
	L.open = 1;
	return 0;
}

void sprof_log_set_busy(int (*busy)(void)) { L.busy = busy; }

void sprof_log(const char *fmt, ...)
{
	if (!L.open) return;
	char line[384];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	if (n < 0) return;
	if (n >= (int)sizeof line) n = (int)sizeof line - 1;
	snprintf(L.last, sizeof L.last, "%.*s", n > 0 && line[n - 1] == '\n' ? n - 1 : n, line);
	if (L.len + (uint32_t)n > LOG_BUF) { L.dropped++; return; }
	memcpy(L.buf + L.len, line, (size_t)n);
	L.len += (uint32_t)n;
}

/* one open / write / close: the FAT size is right after every call */
static int flush_now(void)
{
	if (!L.len && !L.dropped) return 0;
	if (L.dropped) {
		char note[64];
		int n = snprintf(note, sizeof note, "(log: %u lines dropped, buffer full)\n", (unsigned)L.dropped);
		if (L.len + (uint32_t)n <= LOG_BUF) { memcpy(L.buf + L.len, note, (size_t)n); L.len += (uint32_t)n; L.dropped = 0; }
	}
	int marked = sprof__io_begin_own();
	SceUID fd = sceIoOpen(L.path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
	int w = -1;
	if (fd >= 0) {
		w = sceIoWrite(fd, L.buf, L.len);
		sceIoClose(fd);
	}
	sprof__io_end_own(marked);
	if (w == (int)L.len) { L.len = 0; L.writes++; return 0; }
	L.failures++;
	return -1;
}

static void watch_now(uint32_t frame, const char *phase)
{
	if (!L.watch[0]) return;
	char b[320];
	int n = snprintf(b, sizeof b, "t_ms %u\nframe %u\nphase %s\nlast %s\nlog_writes %u failures %u\n",
	                 (unsigned)now_ms(), (unsigned)frame, phase ? phase : "-", L.last, (unsigned)L.writes,
	                 (unsigned)L.failures);
	int marked = sprof__io_begin_own();
	SceUID fd = sceIoOpen(L.watch, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (fd >= 0) {
		sceIoWrite(fd, b, (SceSize)n);
		sceIoClose(fd);
	}
	sprof__io_end_own(marked);
}

void sprof_log_tick(uint32_t frame, const char *phase)
{
	if (!L.open) return;
	if (L.busy && L.busy()) return;                  /* USB or another owner of the Memory Stick */
	uint32_t t = now_ms();
	if (t - L.t_flush >= L.reopen_ms || L.len > LOG_BUF / 4u * 3u) { flush_now(); L.t_flush = t; }
	if (t - L.t_watch >= L.watch_ms) { watch_now(frame, phase); L.t_watch = t; }
}

int sprof_log_flush(void) { return L.open && !(L.busy && L.busy()) ? flush_now() : -1; }

void sprof_log_close(void)
{
	if (!L.open) return;
	if (!(L.busy && L.busy())) flush_now();
	L.open = 0;
}
