#ifndef OPERTUR_TLS_PLATFORM_TIME_H
#define OPERTUR_TLS_PLATFORM_TIME_H
#include <sys/types.h>
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year;
    int tm_wday, tm_yday, tm_isdst;
};
time_t opertur_tls_platform_time(time_t *out);
#endif
