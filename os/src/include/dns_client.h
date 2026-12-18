#ifndef OPERTUR_DNS_CLIENT_H
#define OPERTUR_DNS_CLIENT_H
#ifndef TYPES_H
#include <stdint.h>
/* DNS over the specified IPv4 resolver. Addresses are returned in wire order.
 * A/AAAA and bounded same-resolver alias lookups; no search suffixes, cache or DNSSEC. */
int dns_lookup4_at(const char* name, const uint8_t server[4], uint8_t out[4],
                   unsigned timeout_ms);
/* Use the IPv4 resolver provided by the interface DHCP lease. */
int dns_lookup4(const char* name, uint8_t out[4], unsigned timeout_ms);
int dns_lookup6_at(const char* name, const uint8_t server[4], uint8_t out[16],
                   unsigned timeout_ms);
int dns_lookup6(const char* name, uint8_t out[16], unsigned timeout_ms);
#endif
#endif
