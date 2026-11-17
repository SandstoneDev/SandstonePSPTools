TARGET_LIB = libsdbg.a
OBJS = sdbg.o
CFLAGS = -O2 -G0 -Wall -Wextra -Werror=implicit-function-declaration

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

sdbg.o: sdbg.h sdbg_display.h
