#include <dns_client.h>
#include <errno.h>
#include "syscall.h"

int dns_lookup4_at(const char* name, const uint8_t server[4], uint8_t out[4],
                   unsigned timeout_ms) {
    long ret = __syscall5(SYS_DNS_LOOKUP4_AT, (long)name, (long)server, (long)out, timeout_ms, 0);
    if (ret < 0) { errno = (int)-ret; return -1; }
    return (int)ret;
}

int dns_lookup4(const char* name, uint8_t out[4], unsigned timeout_ms) {
    return dns_lookup4_at(name, 0, out, timeout_ms);
}

int dns_lookup6_at(const char* name, const uint8_t server[4], uint8_t out[16],
                   unsigned timeout_ms) {
    long ret = __syscall5(SYS_DNS_LOOKUP6_AT, (long)name, (long)server, (long)out, timeout_ms, 0);
    if (ret < 0) { errno = (int)-ret; return -1; }
    return (int)ret;
}

int dns_lookup6(const char* name, uint8_t out[16], unsigned timeout_ms) {
    return dns_lookup6_at(name, 0, out, timeout_ms);
}
