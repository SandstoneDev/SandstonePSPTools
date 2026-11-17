TARGET = sdbg
OBJS = sdbg_prx.o trap.o exmrel.o
CFLAGS = -Os -G0 -Wall -fno-pic
ASFLAGS = $(CFLAGS)

BUILD_PRX = 1
PRX_EXPORTS = exports.exp
USE_KERNEL_LIBC = 1
USE_KERNEL_LIBS = 1
PSP_FW_VERSION = 500

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build_prx.mak

sdbg_prx.o: ../lib/sdbg_display.h
