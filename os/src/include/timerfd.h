#ifndef OPERTUR_TIMERFD_H
#define OPERTUR_TIMERFD_H

#define TFD_NONBLOCK 04000

#ifdef TYPES_H
typedef struct {
    struct { int64_t tv_sec, tv_nsec; } it_interval, it_value;
} timerfd_spec_t;
void timerfd_init(void);
int kernel_timerfd_create(int clockid, int flags);
int kernel_timerfd_control(int fd, const timerfd_spec_t* value, timerfd_spec_t* old);
#else
#include <sys/time.h>
struct itimerspec { struct timespec it_interval, it_value; };
/* Native subset: CLOCK_MONOTONIC relative timers; zero flags blocks, TFD_NONBLOCK does not. */
int timerfd_create(int clockid, int flags);
int timerfd_settime(int fd, int flags, const struct itimerspec* value,
                     struct itimerspec* old);
int timerfd_gettime(int fd, struct itimerspec* value);
#endif
#endif
