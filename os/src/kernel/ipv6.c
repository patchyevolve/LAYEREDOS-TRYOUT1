#include "kernel.h"
#include "ipv6.h"
#include "eth.h"
#include "ndp.h"
#include "route.h"
#include "nic.h"
#include "e1000.h"
#include "icmpv6.h"
#include "net_ns.h"
#include "loopback.h"

#define IPV6_HOP_LIMIT 64

static int ipv6_handler_registered = 0;

#define ipv6_initialized (get_current_ns()->ipv6_initialized)
#define ipv6_dispatch (get_current_ns()->ipv6_dispatch)
#define GLOBAL_IPV6 (get_current_ns()->global_ipv6)
#define LINK_LOCAL (get_current_ns()->link_local)
#define ipv6_mcast_groups (get_current_ns()->ipv6_mcast_groups)

int ipv6_register_handler(uint8_t next_header, ipv6_handler_t handler) {
    for (int i = 0; i < IPV6_DISPATCH_SLOTS; i++) {
        if (!ipv6_dispatch[i].handler) {
            ipv6_dispatch[i].next_header = next_header;
            ipv6_dispatch[i].handler = handler;
            return ERR_OK;
        }
    }
    return ERR_NOSPACE;
}

static const uint8_t loop6[16]={ [15]=1 };

int ipv6_is_loopback(const uint8_t* addr) { return !kmemcmp(addr,loop6,16); }
int ipv6_owns_address(const uint8_t* addr) {
    return ipv6_is_loopback(addr) || !kmemcmp(addr,LINK_LOCAL,16) ||
           (ipv6_has_global_addr() && !kmemcmp(addr,GLOBAL_IPV6,16));
}

static void ipv6_dispatch_pkt(const uint8_t* src,const uint8_t* dst,uint8_t next,
                              const uint8_t* payload,uint32_t payload_len) {
    for (int i=0;i<IPV6_DISPATCH_SLOTS;i++)
        if (ipv6_dispatch[i].handler && ipv6_dispatch[i].next_header==next)
            ipv6_dispatch[i].handler(src,dst,next,payload,payload_len);
}

static void ipv6_eth_handler(const uint8_t* src_mac, uint16_t type,
                              const uint8_t* data, uint32_t len) {
    (void)type;
    if (!ipv6_initialized) return;
    if (len < IPV6_HDR_LEN) return;

    const ipv6_hdr_t* hdr = (const ipv6_hdr_t*)data;
    uint32_t ver_tc = __builtin_bswap32(hdr->ver_tc_flow);
    if ((ver_tc >> 28) != 6) return;

    if (ipv6_is_loopback(hdr->src) || ipv6_is_loopback(hdr->dst)) return;

    int dst_is_ll = (kmemcmp(hdr->dst, LINK_LOCAL, 16) == 0);
    int dst_is_global = (ipv6_has_global_addr() && kmemcmp(hdr->dst, GLOBAL_IPV6, 16) == 0);
    int dst_is_mcast = (hdr->dst[0] == 0xFF);
    if (!dst_is_ll && !dst_is_global && !dst_is_mcast &&
        !ipv6_mcast_is_member(hdr->dst)) return;

    ndp_cache_update(hdr->src, src_mac);

    uint8_t next = hdr->next_header;

    uint32_t payload_len = __builtin_bswap16(hdr->payload_len);
    const uint8_t* payload = data + IPV6_HDR_LEN;

    if (payload_len > len - IPV6_HDR_LEN) {
        payload_len = len - IPV6_HDR_LEN;
    }

    ipv6_dispatch_pkt(hdr->src,hdr->dst,next,payload,payload_len);
}

static int ipv6_link_local(const uint8_t* addr) {
    return addr[0] == 0xfe && (addr[1] & 0xc0) == 0x80;
}

void ipv6_pick_source(const uint8_t* dst, uint8_t* out) {
    if (ipv6_is_loopback(dst)) { kmemcpy(out,loop6,16); return; }
    int local = ipv6_link_local(dst) || (dst[0] == 0xff && (dst[1] & 0x0f) <= 2);
    kmemcpy(out, !local && ipv6_has_global_addr() ? GLOBAL_IPV6 : LINK_LOCAL, 16);
}

int ipv6_send_from(const uint8_t* src,const uint8_t* dst,uint8_t next_header,
                   const uint8_t* data,uint32_t len) {
    if (!ipv6_initialized) return ERR_NOSYS;
    if (len>ETH_MTU-IPV6_HDR_LEN) return ERR_INVAL;
    if (ipv6_is_loopback(src) != ipv6_is_loopback(dst)) return ERR_INVAL;
    if (ipv6_is_loopback(dst))
        return loopback_enqueue(ipv6_dispatch_pkt,16,src,dst,next_header,data,len);

    uint8_t buf[IPV6_HDR_LEN + len];
    ipv6_hdr_t* hdr = (ipv6_hdr_t*)buf;

    hdr->ver_tc_flow = __builtin_bswap32(0x60000000);
    hdr->payload_len = __builtin_bswap16(len);
    hdr->next_header = next_header;
    /* Router/Neighbor Discovery is link-local (RFC 4861). */
    hdr->hop_limit = next_header == IPV6_NEXT_ICMPV6 && len >= 1 &&
        data[0] >= 133 && data[0] <= 137 ? 255 : IPV6_HOP_LIMIT;

    kmemcpy(hdr->src,src,16);
    kmemcpy(hdr->dst, dst, 16);
    kmemcpy(buf + IPV6_HDR_LEN, data, len);

    uint8_t next_mac[6];
    int e;
    if (dst[0] == 0xFF) {
        next_mac[0] = 0x33; next_mac[1] = 0x33;
        next_mac[2] = dst[12]; next_mac[3] = dst[13];
        next_mac[4] = dst[14]; next_mac[5] = dst[15];
        e = ERR_OK;
    } else {
        uint8_t next_hop[16];
        if (ipv6_link_local(dst)) kmemcpy(next_hop, dst, 16);
        else if (route_lookup_v6(dst, next_hop) != ERR_OK) return ERR_NOENT;
        e = ndp_resolve(next_hop, next_mac, 3000);
    }
    if (e != ERR_OK) {
        kprintf("[IPv6] NDP resolve failed\n");
        return e;
    }

    e = eth_send(next_mac, ETHERTYPE_IPV6, buf, IPV6_HDR_LEN + len);
    if (e != ERR_OK) {
        kprintf("[IPv6] eth_send failed: %d\n", e);
        return e;
    }

    return ERR_OK;
}

int ipv6_send(const uint8_t* dst,uint8_t next_header,const uint8_t* data,uint32_t len) {
    uint8_t source[16];
    ipv6_pick_source(dst,source);
    return ipv6_send_from(source,dst,next_header,data,len);
}

void ipv6_get_lladdr(uint8_t* addr_out) {
    kmemcpy(addr_out, LINK_LOCAL, 16);
}

void ipv6_set_addr(const uint8_t* addr) {
    kmemcpy(GLOBAL_IPV6, addr, 16);
    kprintf("[IPv6] Global address set\n");
}

int ipv6_has_global_addr(void) {
    for (int i = 0; i < 16; i++)
        if (GLOBAL_IPV6[i] != 0) return 1;
    return 0;
}

int ipv6_mcast_join(const uint8_t* group_addr) {
    if (group_addr[0] != 0xFF) return ERR_INVAL;

    if (ipv6_mcast_is_member(group_addr)) return ERR_OK;

    for (int i = 0; i < IPV6_MAX_MCAST_GROUPS; i++) {
        if (!ipv6_mcast_groups[i].used) {
            kmemcpy(ipv6_mcast_groups[i].addr, group_addr, 16);
            ipv6_mcast_groups[i].used = 1;
            kprintf("[IPv6] Joined multicast group\n");
            ipv6_mcast_update_mta();
            mldv1_send_report(group_addr);
            return ERR_OK;
        }
    }
    return ERR_NOSPACE;
}

int ipv6_mcast_leave(const uint8_t* group_addr) {
    for (int i = 0; i < IPV6_MAX_MCAST_GROUPS; i++) {
        if (ipv6_mcast_groups[i].used &&
            kmemcmp(ipv6_mcast_groups[i].addr, group_addr, 16) == 0) {
            mldv1_send_done(ipv6_mcast_groups[i].addr);
            ipv6_mcast_groups[i].used = 0;
            kprintf("[IPv6] Left multicast group\n");
            ipv6_mcast_update_mta();
            return ERR_OK;
        }
    }
    return ERR_NOENT;
}

int ipv6_mcast_is_member(const uint8_t* group_addr) {
    for (int i = 0; i < IPV6_MAX_MCAST_GROUPS; i++) {
        if (ipv6_mcast_groups[i].used &&
            kmemcmp(ipv6_mcast_groups[i].addr, group_addr, 16) == 0)
            return 1;
    }
    return 0;
}

void ipv6_mcast_update_mta(void) {
    uint8_t mac[6];
    for (int i = 0; i < IPV6_MAX_MCAST_GROUPS; i++) {
        if (ipv6_mcast_groups[i].used) {
            mac[0] = 0x33; mac[1] = 0x33;
            mac[2] = ipv6_mcast_groups[i].addr[12];
            mac[3] = ipv6_mcast_groups[i].addr[13];
            mac[4] = ipv6_mcast_groups[i].addr[14];
            mac[5] = ipv6_mcast_groups[i].addr[15];
            e1000_mta_set(mac);
        }
    }
}

void ipv6_mcast_report_all(void) {
    for (int i = 0; i < IPV6_MAX_MCAST_GROUPS; i++) {
        if (ipv6_mcast_groups[i].used) {
            mldv1_send_report(ipv6_mcast_groups[i].addr);
        }
    }
}

void ipv6_init(void) {
    if (ipv6_initialized) return;

    if (!ipv6_handler_registered) {
        err_t e = eth_register(ETHERTYPE_IPV6, ipv6_eth_handler);
        if (e != ERR_OK) {
            kprintf("[IPv6] Failed to register handler: %d\n", e);
            return;
        }
        ipv6_handler_registered = 1;
    }

    ndp_make_lladdr(nic.mac, LINK_LOCAL);
    kprintf("[IPv6] Initialized, LL=%x:%x:%x:%x:%x:%x:%x:%x\n",
            (uint32_t)((LINK_LOCAL[0]<<8)|LINK_LOCAL[1]),
            (uint32_t)((LINK_LOCAL[2]<<8)|LINK_LOCAL[3]),
            (uint32_t)((LINK_LOCAL[4]<<8)|LINK_LOCAL[5]),
            (uint32_t)((LINK_LOCAL[6]<<8)|LINK_LOCAL[7]),
            (uint32_t)((LINK_LOCAL[8]<<8)|LINK_LOCAL[9]),
            (uint32_t)((LINK_LOCAL[10]<<8)|LINK_LOCAL[11]),
            (uint32_t)((LINK_LOCAL[12]<<8)|LINK_LOCAL[13]),
            (uint32_t)((LINK_LOCAL[14]<<8)|LINK_LOCAL[15]));

    ipv6_initialized = 1;
}
