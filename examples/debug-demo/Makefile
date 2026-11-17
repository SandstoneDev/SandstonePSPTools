TARGET = debug-demo
OBJS = main.o
INCDIR = ../../lib
CFLAGS = -O2 -G0 -Wall -Wextra -Werror=implicit-function-declaration -fno-optimize-sibling-calls
LDFLAGS = -Wl,-Map,debug-demo.map
LIBDIR = ../../lib
LIBS = -lsdbg

BUILD_PRX = 1
PSP_LARGE_MEMORY = 0
PSP_EBOOT_TITLE = SandstoneDebug Exit Check
EXTRA_TARGETS = EBOOT.PBP
EXTRA_CLEAN = debug-demo.map debug-demo.elf debug-demo.prx

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

main.o: ../../lib/sdbg.h build.h
debug-demo.elf: ../../lib/libsdbg.a

PARAM.SFO: Makefile
