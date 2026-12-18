#ifndef OPERTUR_PLATFORM_RTC_H
#define OPERTUR_PLATFORM_RTC_H
#include "types.h"
/* A read-only UTC clock for an explicitly trusted QEMU TCG platform.
 * Not the network-sourced realtime clock. */
int platform_rtc_epoch(uint64_t *out);
#endif
