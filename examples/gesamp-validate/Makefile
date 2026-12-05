# GESAMPV: hardware validation of the gesamp GE-load sampler.
# make (from WSL with PSPDEV on PATH). Needs ../../profiler/libsprof.a (make profiler).
TARGET = GESAMPV
OBJS = main.o
# make EXTRA_CFLAGS=-DGESAMPV_SMOKE -> emulator smoke build (also saves a screenshot at the end)
CFLAGS = -O2 -G0 -Wall -Wextra -Werror $(EXTRA_CFLAGS)
LIBS = -lpspgum -lpspgu -lpsppower -lpspctrl -lm

SANDSTONE_PROFILER = ../../profiler/
include $(SANDSTONE_PROFILER)gesamp.mk

EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = GESAMPV - GE load sampler validation
PSP_EBOOT_ICON = ICON0.PNG
EXTRA_CLEAN = GESAMPV.elf

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

main.o: ../../profiler/gesamp.h Makefile
GESAMPV.elf: ../../profiler/libsprof.a
