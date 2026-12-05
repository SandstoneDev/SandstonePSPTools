TARGET_LIB = libsprof.a
OBJS = sprof.o gesamp.o gesamp_wrap.o gesamp_hooks.o
CFLAGS = -O2 -G0 -Wall -Wextra -Werror
CXXFLAGS = -std=c++17 -fno-exceptions -fno-rtti

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

sprof.o: sprof.hpp gesamp_internal.h Makefile
gesamp.o: gesamp.h gesamp_internal.h Makefile
gesamp_wrap.o: gesamp_internal.h Makefile
gesamp_hooks.o: gesamp_internal.h Makefile
