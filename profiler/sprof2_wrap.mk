# sprof2_wrap.mk - add the memory and Memory Stick counters of sprof2 to a PSPSDK Makefile:
#   OBJS += <path>/sprof2_wrap.o      (compiled from profiler/sprof2_wrap.c, next to sprof2.o)
#   include <path>/sprof2_wrap.mk     (after LDFLAGS is set, before build.mak)
# Remove your own --wrap of the same functions first. Without these flags sprof2 still works; the memory and
# I/O fields of every frame then read 0 (the heap state from mallinfo is kept).
SPROF2_WRAPS = malloc free calloc realloc memalign sceIoOpen sceIoRead sceIoWrite sceIoLseek sceIoLseek32 sceIoClose
LDFLAGS += $(foreach f,$(SPROF2_WRAPS),-Wl,--wrap=$(f))
