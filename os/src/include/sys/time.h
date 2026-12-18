#ifndef _SYS_TIME_H
#define _SYS_TIME_H

#include <sys/types.h>

#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1
#define CLOCK_PLATFORM_UTC 2 /* Read-only trusted platform RTC (not NTP). */

struct timespec {
    time_t tv_sec;
    long   tv_nsec;
};

#endif
