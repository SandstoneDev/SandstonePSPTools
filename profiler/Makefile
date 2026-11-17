TARGET_LIB = libsprof.a
OBJS = sprof.o
CXXFLAGS = -std=c++17 -O2 -G0 -Wall -Wextra -Werror -fno-exceptions -fno-rtti

PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

sprof.o: sprof.hpp Makefile
