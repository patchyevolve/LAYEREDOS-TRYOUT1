#ifndef LOOPBACK_H
#define LOOPBACK_H
#include "types.h"

/* Match the stack's non-fragmenting IPv4/IPv6 datagram size. */
#define LOOPBACK_MTU 1500U
typedef void (*loopback_rx_t)(const uint8_t*, const uint8_t*, uint8_t,
                              const uint8_t*, uint32_t);

void loopback_init(void);
int loopback_online(void);
int loopback_enqueue(loopback_rx_t receive, unsigned width, const uint8_t* src,
                     const uint8_t* dst, uint8_t protocol, const uint8_t* data,
                     uint32_t length);
#endif
