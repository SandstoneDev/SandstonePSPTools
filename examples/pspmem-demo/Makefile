# pspmem demo. make memory-demo from the repository root (needs ../../memory/libpspmem.a).
TARGET = pspmem-demo
OBJS = main.o
INCDIR = ../../memory
CFLAGS = -O2 -G0 -Wall -Wextra -Werror
LIBDIR = ../../memory
LIBS = -lpspmem -lpspgu -lpspge -lpsppower -lpsputility -lpspctrl

# the XMB title carries the build number from build.h
BUILD_NUM := $(shell sed -n 's/^\#define BUILD_NUM \([0-9]*\).*/\1/p' build.h)
EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = pspmem Demo b$(BUILD_NUM) - extra memory
PSP_EBOOT_ICON = ICON0.PNG
PSP_LARGE_MEMORY = 1
EXTRA_CLEAN = pspmem-demo.elf

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

main.o: ../../memory/pspmem.h build.h Makefile
pspmem-demo.elf: ../../memory/libpspmem.a
PARAM.SFO: Makefile build.h
