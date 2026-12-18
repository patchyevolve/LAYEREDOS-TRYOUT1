#ifndef DNS_H
#define DNS_H

#define DNS_LOOKUP_MAX_MS 12000U

#include "types.h"

#define DNS_PORT          53
#define DNS_MAX_PACKET    512
#define DNS_TYPE_A        1
#define DNS_TYPE_AAAA     28
#define DNS_CLASS_IN      1

void dns_init(void);
void dns_set_resolver_v4(const uint8_t addr[4]);
int dns_lookup4(const char* name, uint8_t out[4], unsigned timeout_ms);
int dns_lookup4_at(const char* name, const uint8_t server[4], uint8_t out[4], unsigned timeout_ms);
int dns_lookup6(const char* name, uint8_t out[16], unsigned timeout_ms);
int dns_lookup6_at(const char* name, const uint8_t server[4], uint8_t out[16], unsigned timeout_ms);
int dns_resolve(const char* hostname, uint8_t* addr_out, int* af_out, int timeout_ms);

#endif
