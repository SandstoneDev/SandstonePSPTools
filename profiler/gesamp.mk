# gesamp link snippet. Include after setting LIBDIR/LIBS, before build.mak:
#   SANDSTONE_PROFILER ?= path/to/SandstonePSPTools/profiler
#   include $(SANDSTONE_PROFILER)/gesamp.mk
# It adds the include/lib paths, -lsprof, and the stall-address wraps that make
# sceGeDrawSync(1) report STALLING for libgu lists (see gesamp_wrap.c).
# The -u pulls gesamp_wrap.o out of libsprof.a even though libpspgu is linked after it.
# Remove any other __wrap_sceGeListUpdateStallAddr/EnQueue/EnQueueHead in the app.
SANDSTONE_PROFILER ?= $(dir $(lastword $(MAKEFILE_LIST)))
INCDIR += $(SANDSTONE_PROFILER)
LIBDIR += $(SANDSTONE_PROFILER)
LIBS := -lsprof $(LIBS)
LDFLAGS += -Wl,--wrap=sceGeListUpdateStallAddr -Wl,--wrap=sceGeListEnQueue \
           -Wl,--wrap=sceGeListEnQueueHead -Wl,-u,__wrap_sceGeListUpdateStallAddr
