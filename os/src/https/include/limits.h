#ifndef OPERTUR_TLS_PLATFORM_LIMITS_H
#define OPERTUR_TLS_PLATFORM_LIMITS_H
#include_next <limits.h>
#undef LONG_MIN
#undef LONG_MAX
#undef ULONG_MAX
#define LONG_MAX __LONG_MAX__
#define LONG_MIN (-LONG_MAX - 1L)
#define ULONG_MAX (2UL * LONG_MAX + 1UL)
#endif
