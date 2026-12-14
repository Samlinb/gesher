// gesher-base: POSIX additions to <limits.h>.
#pragma once

#include_next <limits.h>

#ifndef PTHREAD_STACK_MIN
#define PTHREAD_STACK_MIN 16384
#endif
// MinGW defines PATH_MAX as Win32's legacy 260-character limit. These are
// Linux interfaces: realpath and its callers share the 4096-byte contract,
// while MapPath opens longer Windows names through extended DOS syntax.
#undef PATH_MAX
#define PATH_MAX 4096
#ifndef NAME_MAX
#define NAME_MAX 255
#endif
#ifndef IOV_MAX
#define IOV_MAX 1024
#endif
