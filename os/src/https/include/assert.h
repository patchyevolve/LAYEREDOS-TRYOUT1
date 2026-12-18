#ifndef OPERTUR_TLS_PLATFORM_ASSERT_H
#define OPERTUR_TLS_PLATFORM_ASSERT_H
#include <stdlib.h>
#ifdef NDEBUG
#define assert(x) ((void)0)
#else
#define assert(x) ((x) ? (void)0 : abort())
#endif
#endif
