#include <time.h>
#include <string.h>
#include <unistd.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>
#include <psa/crypto_extra.h>
#include "entropy_x86.h"

time_t opertur_tls_platform_time(time_t *out) {
    struct timespec now;
    time_t t = (time_t)-1;
    /* Never fall back to unauthenticated network time. */
    if (!clock_gettime(CLOCK_PLATFORM_UTC, &now) &&
        now.tv_sec >= 1577836800LL && now.tv_sec < 4102444800LL) t = now.tv_sec;
    if (out) *out = t;
    return t;
}

static int leap(int y) { return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0); }
struct tm *mbedtls_platform_gmtime_r(const mbedtls_time_t *input, struct tm *out) {
    if (!input || !out || *input < 0 || *input >= 4102444800LL) return NULL;
    memset(out, 0, sizeof(*out));
    uint64_t seconds = (uint64_t)*input, days = seconds / 86400U;
    unsigned minute = (unsigned)(seconds % 86400U) / 60U;
    out->tm_sec = (int)(seconds % 60U);
    out->tm_min = (int)(minute % 60U);
    out->tm_hour = (int)(minute / 60U);
    out->tm_wday = (int)((days + 4U) % 7U);
    int year = 1970;
    while (days >= 365U + (unsigned)leap(year)) {
        days -= 365U + (unsigned)leap(year);
        year++;
    }
    out->tm_year = year - 1900;
    out->tm_yday = (int)days;
    const unsigned lengths[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    for (int month = 0; month < 12; ++month) {
        unsigned n = lengths[month] + (month == 1 && leap(year));
        if (days < n) { out->tm_mon = month; out->tm_mday = (int)days + 1; return out; }
        days -= n;
    }
    return NULL;
}

psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t *ctx,
                                           uint8_t *out, size_t size, size_t *produced) {
    (void)ctx;
    if (!produced) return PSA_ERROR_INVALID_ARGUMENT;
    *produced = 0;
    if (opertur_tls_entropy(out, size)) return PSA_ERROR_INSUFFICIENT_ENTROPY;
    *produced = size;
    return PSA_SUCCESS;
}

mbedtls_ms_time_t mbedtls_ms_time(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) || t.tv_sec < 0 || t.tv_nsec < 0) return 0;
    return (mbedtls_ms_time_t)t.tv_sec * 1000 + (mbedtls_ms_time_t)t.tv_nsec / 1000000;
}
