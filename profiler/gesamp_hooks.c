/* Hook pointers shared by gesamp.c, gesamp_wrap.c and sprof.cpp (see gesamp_internal.h). */
#include "gesamp_internal.h"

volatile gesamp_hooks gesamp_hook = { 0, 1, 0, 0, 0, 0 };
