TARGET_LIB = libpspmem.a
OBJS = pspmem.o
CFLAGS = -O2 -G0 -Wall -Wextra -Werror

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

pspmem.o: pspmem.h Makefile
