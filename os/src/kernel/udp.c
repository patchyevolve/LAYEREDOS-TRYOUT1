#include "kernel.h"
#include "udp.h"
#include "epoll.h"
#include "ipv4.h"
#include "ipv6.h"
#include "route.h"
#include "nic.h"
#include "eth.h"
#include "sched.h"
#include "hpet.h"
#include "eth.h"
#include "sync.h"
#include "net_ns.h"

#define udp_initialized (get_current_ns()->udp_initialized)
#define udp_endpoints (get_current_ns()->udp_endpoints)
#define udp_lock (get_current_ns()->udp_lock)

static uint16_t udp_htons(uint16_t v) { return __builtin_bswap16(v); }

/* Work in network byte order for every word of the pseudo-header and
 * payload. Only the final scalar is converted for storage in the header. */
static uint32_t udp_sum_bytes(uint32_t sum, const uint8_t* data, uint32_t len) {
    while (len >= 2) {
        sum += ((uint32_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len) sum += (uint32_t)data[0] << 8;
    return sum;
}

static uint16_t udp_finish_checksum(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
    return udp_htons((uint16_t)~sum);
}

static uint16_t udp_checksum_v4(const void* data, uint32_t len,
                                ipv4_addr_t src, ipv4_addr_t dst) {
    uint32_t sum = udp_sum_bytes(len + 17, src.bytes, sizeof src.bytes);
    sum = udp_sum_bytes(sum, dst.bytes, sizeof dst.bytes);
    return udp_finish_checksum(udp_sum_bytes(sum, data, len));
}

static uint16_t udp_checksum_v6(const void* data, uint32_t len,
                                const uint8_t* src, const uint8_t* dst) {
    uint32_t sum = udp_sum_bytes((len >> 16) + (len & 0xffffU) + 17, src, 16);
    sum = udp_sum_bytes(sum, dst, 16);
    return udp_finish_checksum(udp_sum_bytes(sum, data, len));
}

#ifdef NET_SELF_TEST
int udp_test_wire_checksums(void) {
    /* Independent expected wire values for an odd-length "hello" datagram.
     * This catches endian mistakes that local send/receive can share. */
    uint8_t datagram[] = {0x04,0xd2,0x27,0x0f,0,13,0,0,'h','e','l','l','o'};
    ipv4_addr_t src = {.bytes={192,0,2,1}}, dst = {.bytes={198,51,100,2}};
    const uint8_t src6[16]={0x20,1,0x0d,0xb8,0,0,0,0,0,0,0,0,0,0,0,1};
    const uint8_t dst6[16]={0x20,1,0x0d,0xb8,0,0,0,0,0,0,0,0,0,0,0,2};
    if (udp_htons(udp_checksum_v4(datagram,sizeof datagram,src,dst)) != 0xa3e9 ||
        udp_htons(udp_checksum_v6(datagram,sizeof datagram,src6,dst6)) != 0x34ac) return 0;
    datagram[6]=0xa3;
    datagram[7]=0xe9;
    if (udp_checksum_v4(datagram,sizeof datagram,src,dst)) return 0;
    datagram[6]=0x34;
    datagram[7]=0xac;
    return !udp_checksum_v6(datagram,sizeof datagram,src6,dst6);
}
#endif

int udp_sendto(int af,const void* dst_ip,uint16_t dst_port,
               uint16_t src_port,const uint8_t* data,uint32_t len) {
    return udp_sendto_from(af,NULL,dst_ip,dst_port,src_port,data,len);
}

int udp_sendto_from(int af,const uint8_t* source,const void* dst_ip,uint16_t dst_port,
                    uint16_t src_port,const uint8_t* data,uint32_t len) {
    if (!udp_initialized) return ERR_NOSYS;

    if (len > UDP_DGRAM_MAX_SIZE) return ERR_INVAL;
    uint32_t total = UDP_HDR_LEN + len;
    uint8_t buf[UDP_HDR_LEN + UDP_DGRAM_MAX_SIZE];
    udp_hdr_t* hdr = (udp_hdr_t*)buf;

    hdr->src_port = udp_htons(src_port);
    hdr->dst_port = udp_htons(dst_port);
    hdr->length = udp_htons(total);
    hdr->checksum = 0;
    kmemcpy(buf + UDP_HDR_LEN, data, len);

    int e;
    if (af == AF_INET) {
        ipv4_addr_t dst = *(const ipv4_addr_t*)dst_ip;
        ipv4_addr_t my_ip=ipv4_pick_source(dst);
        const uint8_t zero[4]={0};
        if (source && kmemcmp(source,zero,4)) {
            kmemcpy(my_ip.bytes,source,4);
            if (!ipv4_is_loopback(my_ip) && !ipv4_addr_equal(my_ip,ipv4_get_addr())) return ERR_INVAL;
        }
        hdr->checksum = udp_checksum_v4(buf, total, my_ip, dst);
        if (!hdr->checksum) hdr->checksum = 0xffff;
        e = ipv4_send_from(my_ip,dst,17,buf,total);
    } else {
        uint8_t my_ip[16];
        const uint8_t zero[16]={0};
        if (source && kmemcmp(source,zero,16)) {
            if (!ipv6_owns_address(source)) return ERR_INVAL;
            kmemcpy(my_ip,source,16);
        }
        else ipv6_pick_source(dst_ip,my_ip);
        hdr->checksum = udp_checksum_v6(buf, total, my_ip,
                                         (const uint8_t*)dst_ip);
        if (!hdr->checksum) hdr->checksum = 0xffff;
        e = ipv6_send_from(my_ip,dst_ip,17,buf,total);
    }

    if (e != ERR_OK) return e;
    return (int)len;
}

/* ---- Endpoint API ---- */

int udp_bind_endpoint(int af, const uint8_t* addr, uint16_t port,
                       int recv_timeout, int send_timeout, int ipv6only) {
    if (!udp_initialized) return ERR_NOSYS;
    cpu_flags_t flags;
    spinlock_acquire(&udp_lock, &flags);

    /* Check same-family conflict */
    for (int i = 0; i < UDP_MAX_ENDPOINTS; i++) {
        if (udp_endpoints[i].used &&
            udp_endpoints[i].af == af &&
            udp_endpoints[i].port == port) {
            spinlock_release(&udp_lock, flags);
            return ERR_BUSY;
        }
    }

    /* Cross-family conflict: IPv6 dual-stack (ipv6only=0) conflicts with
     * IPv4 on the same port, and vice-versa. */
    if (af == AF_INET6 && !ipv6only) {
        for (int i = 0; i < UDP_MAX_ENDPOINTS; i++) {
            if (udp_endpoints[i].used &&
                udp_endpoints[i].af == AF_INET &&
                udp_endpoints[i].port == port) {
                spinlock_release(&udp_lock, flags);
                return ERR_BUSY;
            }
        }
    }
    if (af == AF_INET) {
        for (int i = 0; i < UDP_MAX_ENDPOINTS; i++) {
            if (udp_endpoints[i].used &&
                udp_endpoints[i].af == AF_INET6 &&
                udp_endpoints[i].port == port &&
                !udp_endpoints[i].ipv6only) {
                spinlock_release(&udp_lock, flags);
                return ERR_BUSY;
            }
        }
    }

    for (int i = 0; i < UDP_MAX_ENDPOINTS; i++) {
        if (!udp_endpoints[i].used) {
            kmemset(&udp_endpoints[i], 0, sizeof(udp_endpoint_t));
            udp_endpoints[i].af = af;
            udp_endpoints[i].port = port;
            if (addr) kmemcpy(udp_endpoints[i].addr, addr, (af == AF_INET) ? 4 : 16);
            udp_endpoints[i].recv_timeout = recv_timeout;
            udp_endpoints[i].send_timeout = send_timeout;
            udp_endpoints[i].ipv6only = ipv6only;
            udp_endpoints[i].used = 1;
            spinlock_release(&udp_lock, flags);
            return ERR_OK;
        }
    }
    spinlock_release(&udp_lock, flags);
    return ERR_NOSPACE;
}

udp_endpoint_t* udp_find_endpoint(int af, uint16_t port) {
    cpu_flags_t flags;
    spinlock_acquire(&udp_lock, &flags);
    for (int i = 0; i < UDP_MAX_ENDPOINTS; i++) {
        if (udp_endpoints[i].used &&
            udp_endpoints[i].af == af &&
            udp_endpoints[i].port == port) {
            spinlock_release(&udp_lock, flags);
            return &udp_endpoints[i];
        }
    }
    spinlock_release(&udp_lock, flags);
    return NULL;
}

void udp_endpoint_watch(udp_endpoint_t* ep,const void* owner) {
    if (!ep) return;
    cpu_flags_t flags;
    spinlock_acquire(&udp_lock,&flags);
    ep->poll_owner=owner;
    if (ep->q_count) epoll_signal_source(owner);
    spinlock_release(&udp_lock,flags);
}

int udp_endpoint_ready(udp_endpoint_t* ep,uint64_t* epoch) {
    if (!ep) {
        if (epoch) *epoch=0;
        return 0;
    }
    cpu_flags_t flags;
    spinlock_acquire(&udp_lock,&flags);
    int ready=ep->used && ep->q_count>0;
    if (epoch) *epoch=ep->ready_epoch;
    spinlock_release(&udp_lock,flags);
    return ready;
}

void udp_unbind_endpoint(udp_endpoint_t* ep) {
    if (!ep) return;
    cpu_flags_t flags;
    spinlock_acquire(&udp_lock, &flags);
    for (int i = 0; i < UDP_MAX_ENDPOINTS; i++) {
        if (&udp_endpoints[i] == ep) {
            udp_endpoints[i].used = 0;
            spinlock_release(&udp_lock, flags);
            return;
        }
    }
    spinlock_release(&udp_lock, flags);
}

void udp_endpoint_enqueue(udp_endpoint_t* ep, int af, const void* src_ip,
                           uint16_t src_port,
                           const uint8_t* data, uint32_t len) {
    if (ep->q_count >= UDP_DGRAM_QUEUE_SIZE) return;

    udp_dgram_t* d = &ep->queue[ep->q_tail];
    d->af = af;
    kmemcpy(d->src_addr, src_ip, (af == AF_INET) ? 4 : 16);
    d->src_port = src_port;
    d->len = len < UDP_DGRAM_MAX_SIZE ? len : UDP_DGRAM_MAX_SIZE;
    kmemcpy(d->data, data, d->len);

    ep->q_tail = (ep->q_tail + 1) % UDP_DGRAM_QUEUE_SIZE;
    if (ep->q_count++==0) {
        if (++ep->ready_epoch==0) ++ep->ready_epoch;
        epoll_signal_source(ep->poll_owner);
    }
}

int udp_endpoint_dequeue(udp_endpoint_t* ep, uint8_t* buf, uint32_t size,
                          int* out_af, void* out_src_addr,
                          uint16_t* out_src_port, int timeout_ms) {
    uint64_t hpet_deadline = 0;
    if (hpet_present)
        hpet_deadline = hpet_ns() + (uint64_t)timeout_ms * 1000000ULL;

    for (;;) {
        eth_rx_poll();
        cpu_flags_t flags;
        spinlock_acquire(&udp_lock, &flags);
        if (ep->q_count > 0) {
            udp_dgram_t* d = &ep->queue[ep->q_head];
            uint32_t copy_len = size < d->len ? size : d->len;
            kmemcpy(buf, d->data, copy_len);

            if (out_af) *out_af = d->af;
            if (out_src_addr) {
                kmemcpy(out_src_addr, d->src_addr, (d->af == AF_INET) ? 4 : 16);
            }
            if (out_src_port) *out_src_port = d->src_port;

            ep->q_head = (ep->q_head + 1) % UDP_DGRAM_QUEUE_SIZE;
            ep->q_count--;
            spinlock_release(&udp_lock, flags);
            return (int)copy_len;
        }
        spinlock_release(&udp_lock, flags);

        /* HPET-based timeout (works even if APIC timer is stuck) */
        if (hpet_present) {
            if (hpet_ns() >= hpet_deadline)
                return ERR_TIMEOUT;
            /* The early DHCP path still needs polling before the dedicated
             * NIC worker starts. A yield leaves us runnable, keeping BSP
             * fully busy even with no packets. Pace polls without delaying
             * empty/nonblocking receives or changing the deadline clock. */
            thread_sleep(1);
        } else {
            /* APIC/PIT fallback: decrement timeout in ~10ms steps */
            if (timeout_ms <= 0)
                return ERR_TIMEOUT;
            thread_sleep(10);
            timeout_ms -= 10;
        }
    }
}

/* ---- Packet handling ---- */

static void udp_handle_common(int af, const void* src_ip, const void* dst_ip,
                               const uint8_t* data, uint32_t len) {
    if (len < UDP_HDR_LEN) return;
    const udp_hdr_t* hdr = (const udp_hdr_t*)data;
    uint32_t udp_len = udp_htons(hdr->length);
    if (udp_len < UDP_HDR_LEN || udp_len > len) return;
    len = udp_len;

    /* Validate checksum:
     * Standard validation: compute checksum over pseudo-header + full UDP segment
     * (including the checksum field as-is). Result should be 0 for a valid packet. */
    uint16_t wire_csum = hdr->checksum;
    if (af == AF_INET) {
        /* IPv4: checksum is optional (0 means no checksum) */
        if (wire_csum != 0) {
            /* Compute checksum over full data including wire checksum field.
             * Valid packet produces calc=0 (1's complement of 0xFFFF). */
            uint16_t calc = udp_checksum_v4(data, len,
                                             *(const ipv4_addr_t*)src_ip,
                                             *(const ipv4_addr_t*)dst_ip);
            if (calc != 0) {
                KDEBUG("[UDP] IPv4 checksum mismatch: wire=0x%04x calc=0x%04x\n",
                       wire_csum, calc);
                return;
            }
        }
    } else {
        /* IPv6: checksum is mandatory */
        if (wire_csum == 0) {
            KDEBUG("[UDP] IPv6 zero checksum, dropping\n");
            return;
        }
        uint16_t calc = udp_checksum_v6(data, len,
                                         (const uint8_t*)src_ip,
                                         (const uint8_t*)dst_ip);
        if (calc != 0) {
            KDEBUG("[UDP] IPv6 checksum mismatch: wire=0x%04x calc=0x%04x\n",
                   wire_csum, calc);
            return;
        }
    }

    uint16_t dst_port = udp_htons(hdr->dst_port);
    uint16_t src_port = udp_htons(hdr->src_port);
    uint32_t payload_len = len - UDP_HDR_LEN;
    const uint8_t* payload = data + UDP_HDR_LEN;

    for (int i = 0; i < UDP_MAX_ENDPOINTS; i++) {
        if (udp_endpoints[i].used &&
            udp_endpoints[i].af == af &&
            udp_endpoints[i].port == dst_port) {
            const uint8_t zero[16]={0};
            unsigned width=af==AF_INET?4:16;
            if (kmemcmp(udp_endpoints[i].addr,zero,width) &&
                kmemcmp(udp_endpoints[i].addr,dst_ip,width)) continue;
            udp_endpoint_enqueue(&udp_endpoints[i], af, src_ip,
                                  src_port, payload, payload_len);
            return;
        }
    }
}

static void udp_ipv4_handler(ipv4_addr_t src, ipv4_addr_t dst,
                               uint8_t protocol,
                               const uint8_t* data, uint32_t len) {
    (void)protocol;
    cpu_flags_t flags;
    spinlock_acquire(&udp_lock, &flags);
    udp_handle_common(AF_INET, &src, &dst, data, len);
    spinlock_release(&udp_lock, flags);
}

static void udp_ipv6_handler(const uint8_t* src, const uint8_t* dst,
                               uint8_t next_header,
                               const uint8_t* data, uint32_t len) {
    (void)next_header;
    cpu_flags_t flags;
    spinlock_acquire(&udp_lock, &flags);
    udp_handle_common(AF_INET6, src, dst, data, len);
    spinlock_release(&udp_lock, flags);
}

void udp_init(void) {
    if (udp_initialized) return;

    spinlock_init(&udp_lock, "udp");

    ipv4_register_handler(17, udp_ipv4_handler);
    ipv6_register_handler(17, udp_ipv6_handler);
    kprintf("[UDP] Initialized\n");

    udp_initialized = 1;
}
