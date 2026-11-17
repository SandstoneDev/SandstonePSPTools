TARGET = profiler-demo
OBJS = main.o
INCDIR = ../../profiler
CXXFLAGS = -std=c++17 -O2 -G0 -Wall -Wextra -Werror -fno-exceptions -fno-rtti
LIBDIR = ../../profiler
LIBS = -lsprof -lpspgu

BUILD_PRX = 1
PSP_LARGE_MEMORY = 0
PSP_EBOOT_TITLE = SandstoneProfiler Demo
EXTRA_TARGETS = EBOOT.PBP
EXTRA_CLEAN = profiler-demo.elf profiler-demo.prx

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

main.o: ../../profiler/sprof.hpp Makefile
profiler-demo.elf: ../../profiler/libsprof.a
