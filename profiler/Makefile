TARGET_LIB = libsprof.a
OBJS = sprof.o sprof2.o sprof2_wrap.o sprof2_hw.o sprof2_log.o gesamp.o gesamp_wrap.o gesamp_hooks.o
CFLAGS = -O2 -G0 -Wall -Wextra -Werror
CXXFLAGS = -std=c++17 -fno-exceptions -fno-rtti

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

sprof.o: sprof.hpp gesamp_internal.h Makefile
gesamp.o: gesamp.h gesamp_internal.h Makefile
gesamp_wrap.o: gesamp_internal.h Makefile
gesamp_hooks.o: gesamp_internal.h Makefile
sprof2.o: sprof2.h Makefile
sprof2_wrap.o: sprof2.h Makefile
sprof2_hw.o: sprof2.h Makefile
sprof2_log.o: sprof2.h Makefile
