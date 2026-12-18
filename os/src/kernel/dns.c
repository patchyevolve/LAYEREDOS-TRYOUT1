#include "kernel.h"
#include "dns.h"
#include "udp.h"
#include "tcp.h"
#include "kmalloc.h"
#include "route.h"
#include "sched.h"
#include "hal.h"
#include "random.h"
#include "net_ns.h"

static int dns_initialized = 0;

static int dns_lookup_at(const char* name, const uint8_t server[4], uint16_t qtype,
                         uint8_t* out, unsigned timeout_ms);

void dns_set_resolver_v4(const uint8_t addr[4]) {
    kmemcpy(get_current_ns()->resolver_ipv4, addr, 4);
}

int dns_lookup4(const char* name, uint8_t out[4], unsigned timeout_ms) {
    uint8_t resolver[4];
    kmemcpy(resolver, get_current_ns()->resolver_ipv4, sizeof resolver);
    if (!(resolver[0] | resolver[1] | resolver[2] | resolver[3])) return ERR_NOENT;
    return dns_lookup4_at(name, resolver, out, timeout_ms);
}

int dns_lookup6(const char* name, uint8_t out[16], unsigned timeout_ms) {
    uint8_t resolver[4];
    kmemcpy(resolver, get_current_ns()->resolver_ipv4, sizeof resolver);
    if (!(resolver[0] | resolver[1] | resolver[2] | resolver[3])) return ERR_NOENT;
    return dns_lookup6_at(name, resolver, out, timeout_ms);
}

int dns_lookup4_at(const char* name, const uint8_t server[4], uint8_t out[4],
                   unsigned timeout_ms) {
    return dns_lookup_at(name, server, DNS_TYPE_A, out, timeout_ms);
}

int dns_lookup6_at(const char* name, const uint8_t server[4], uint8_t out[16],
                   unsigned timeout_ms) {
    return dns_lookup_at(name, server, DNS_TYPE_AAAA, out, timeout_ms);
}

static int dns_encode_name(uint8_t* buf, int bufsize, const char* hostname) {
    int pos = 0;
    while (*hostname) {
        const char* dot = hostname;
        while (*dot && *dot != '.') dot++;
        int len = (int)(dot - hostname);
        if (len > 63) return ERR_NAMETOOLONG;
        if (pos + 1 + len > bufsize) return ERR_NOSPACE;
        buf[pos++] = (uint8_t)len;
        kmemcpy(buf + pos, hostname, len);
        pos += len;
        hostname = dot;
        if (*dot == '.') hostname++;
    }
    if (pos >= bufsize) return ERR_NOSPACE;
    buf[pos++] = 0;
    return pos;
}

static int dns_build_query(uint8_t* buf, int bufsize,
                            const char* hostname, uint16_t qtype,
                            uint16_t txid) {
    if (bufsize < 12) return ERR_NOSPACE;
    buf[0] = (uint8_t)(txid >> 8);
    buf[1] = (uint8_t)(txid);
    buf[2] = 0x01;
    buf[3] = 0x00;
    buf[4] = 0;
    buf[5] = 1;
    buf[6] = 0;
    buf[7] = 0;
    buf[8] = 0;
    buf[9] = 0;
    buf[10] = 0;
    buf[11] = 0;
    int pos = 12;
    int e = dns_encode_name(buf + pos, bufsize - pos, hostname);
    if (e < 0) return e;
    pos += e;
    if (pos + 4 > bufsize) return ERR_NOSPACE;
    buf[pos++] = (uint8_t)(qtype >> 8);
    buf[pos++] = (uint8_t)(qtype);
    buf[pos++] = 0;
    buf[pos++] = DNS_CLASS_IN;
    return pos;
}

#define DNS_WIRE_NAME_MAX 255
#define DNS_ALIAS_HOPS 8
#define DNS_QUERY_FOLLOW 1
#define DNS_QUERY_TCP 2
#define DNS_TCP_CAP 4096

/* Decode a compressed RFC 1035 name, keeping label boundaries and folding
 * ASCII case for matching. Return the end of the original encoded field. */
static int dns_read_name(const uint8_t* pkt, int n, int pos,
                         uint8_t out[DNS_WIRE_NAME_MAX], int* out_len) {
    int end = -1, length = 0, last_pointer = n;
    while (pos < n) {
        unsigned label = pkt[pos];
        if ((label & 0xc0) == 0xc0) {
            if (n - pos < 2 || pos >= last_pointer) return ERR_INVAL;
            int target = (int)((label & 63) << 8) | pkt[pos + 1];
            if (target < 12 || target >= pos) return ERR_INVAL;
            last_pointer = pos;
            if (end < 0) end = pos + 2;
            pos = target;
            continue;
        }
        if (label > 63 || (int)label > n - pos - 1 ||
            length + 1 + (int)label > DNS_WIRE_NAME_MAX) return ERR_INVAL;
        out[length++] = (uint8_t)label;
        pos++;
        if (!label) {
            *out_len = length;
            return end < 0 ? pos : end;
        }
        for (unsigned i = 0; i < label; ++i) {
            uint8_t c = pkt[pos++];
            out[length++] = (c >= 'A' && c <= 'Z') ? (uint8_t)(c + ('a' - 'A')) : c;
        }
    }
    return ERR_INVAL;
}

int dns_resolve(const char* hostname, uint8_t* addr_out, int* af_out, int timeout_ms) {
    if (!hostname || !addr_out || !af_out) return ERR_INVAL;
    int ret = dns_lookup4(hostname, addr_out, timeout_ms <= 0 ? 5000 : (unsigned)timeout_ms);
    if (!ret) *af_out = AF_INET;
    return ret;
}

void dns_init(void) {
    if (dns_initialized) return;
    dns_initialized = 1;
    kprintf("[DNS] IPv4 resolver ready; default supplied by DHCP\n");
}

/* Accept only the requested address type for its owner or an owner linked to it
 * through validated answer-section aliases. Answer order is immaterial. */
static int lookup_response(const uint8_t* packet, int n, const uint8_t* query,
                           int qlen, uint16_t qtype, uint8_t* out,
                           uint8_t follow[DNS_WIRE_NAME_MAX], int* follow_len,
                           unsigned* budget) {
    unsigned address_len = qtype == DNS_TYPE_AAAA ? 16U : 4U;
    if (n < qlen || packet[0] != query[0] || packet[1] != query[1]) return ERR_AGAIN;
    if ((packet[2] & 0xf8) != 0x80 || packet[4] != 0 || packet[5] != 1 ||
        kmemcmp(packet + 12, query + 12, (size_t)qlen - 12)) return ERR_INVAL;
    if (packet[2] & 0x02) return DNS_QUERY_TCP;
    if ((packet[3] & 15) == 3) return ERR_NOENT;
    if (packet[3] & 15) return ERR_GENERAL;
    unsigned answers = ((unsigned)packet[6] << 8) | packet[7];
    uint8_t want[DNS_WIRE_NAME_MAX], owner[DNS_WIRE_NAME_MAX], alias[DNS_WIRE_NAME_MAX];
    int want_len;
    if (dns_read_name(query, qlen, 12, want, &want_len) != qlen - 4) return ERR_INVAL;
    int redirected = 0;
    for (;;) {
        int pos = qlen, alias_len = 0;
        const uint8_t* found = NULL;
        for (unsigned i = 0; i < answers; ++i) {
            int owner_len;
            int end = dns_read_name(packet, n, pos, owner, &owner_len);
            if (end < 0 || n - end < 10) return ERR_INVAL;
            const uint8_t* rr = packet + end;
            unsigned type = ((unsigned)rr[0] << 8) | rr[1];
            unsigned len = ((unsigned)rr[8] << 8) | rr[9];
            pos = end + 10;
            if (len > (unsigned)(n - pos)) return ERR_INVAL;
            if (owner_len == want_len && !kmemcmp(owner, want, (size_t)want_len) &&
                rr[2] == 0 && rr[3] == DNS_CLASS_IN) {
                if (type == qtype && len == address_len && !found) found = packet + pos;
                if (type == 5U) {
                    if (alias_len || dns_read_name(packet, n, pos, alias, &alias_len) != pos + (int)len)
                        return ERR_INVAL;
                }
            }
            pos += (int)len;
        }
        if (found && alias_len) return ERR_INVAL;
        if (found) { kmemcpy(out, found, address_len); return ERR_OK; }
        if (!alias_len) {
            if (!redirected) return ERR_NOENT;
            kmemcpy(follow, want, (size_t)want_len);
            *follow_len = want_len;
            return DNS_QUERY_FOLLOW;
        }
        if (!*budget || (want_len == alias_len && !kmemcmp(want, alias, (size_t)want_len)))
            return ERR_INVAL;
        --*budget;
        redirected = 1;
        kmemcpy(want, alias, (size_t)alias_len);
        want_len = alias_len;
    }
}

static unsigned budget_ms(uint64_t start, unsigned ms) {
    uint64_t spent = (hal_timer_get_ns() - start) / 1000000;
    return spent >= ms ? 0 : ms - (unsigned)spent;
}
static int read_stream(tcp_conn_t* conn, uint8_t* out, unsigned len, uint64_t start, unsigned ms) {
    for (unsigned at = 0; at < len; ) {
        unsigned left = budget_ms(start, ms);
        if (left < 50) return ERR_TIMEOUT;
        int n = tcp_conn_recv(conn, out + at, len - at, (int)left);
        if (n <= 0) return n < 0 ? n : ERR_IO;
        at += (unsigned)n;
    }
    return ERR_OK;
}
static int dns_over_tcp(const uint8_t server[4], const uint8_t* query, int qlen,
                        uint16_t qtype, uint8_t* out, uint8_t follow[DNS_WIRE_NAME_MAX],
                        int* follow_len, unsigned* aliases, uint64_t start, unsigned ms) {
    unsigned left = budget_ms(start, ms);
    if (left < 50) return ERR_TIMEOUT;
    tcp_conn_t* conn = tcp_conn_create(AF_INET);
    if (!conn) return ERR_BUSY;
    ipv4_addr_t peer;
    kmemcpy(peer.bytes, server, 4);
    int ret = tcp_conn_connect(conn, &peer, DNS_PORT, (int)left);
    if (ret) { tcp_conn_destroy(conn); return ret; }
    uint8_t stream[DNS_MAX_PACKET + 2];
    stream[0] = (uint8_t)(qlen >> 8);
    stream[1] = (uint8_t)qlen;
    kmemcpy(stream + 2, query, (size_t)qlen);
    uint8_t header[2];
    uint8_t* packet = NULL;
    left = budget_ms(start, ms);
    if (left < 50) { ret = ERR_TIMEOUT; goto close; }
    conn->send_timeout = (int)left;
    ret = tcp_conn_send(conn, stream, (uint32_t)qlen + 2);
    if (ret != qlen + 2) { if (ret >= 0) ret = ERR_IO; goto close; }
    ret = read_stream(conn, header, 2, start, ms);
    if (ret) goto close;
    unsigned len = ((unsigned)header[0] << 8) | header[1];
    if (len < 12 || len > DNS_TCP_CAP) { ret = ERR_INVAL; goto close; }
    packet = kmalloc(len);
    if (!packet) { ret = ERR_NOMEM; goto close; }
    ret = read_stream(conn, packet, len, start, ms);
    if (!ret) {
        ret = lookup_response(packet, (int)len, query, qlen, qtype, out, follow, follow_len, aliases);
        if (ret == DNS_QUERY_TCP || ret == ERR_AGAIN) ret = ERR_INVAL;
    }
close:
    if (packet) kfree(packet);
    tcp_conn_close(conn);
    return ret;
}

static int dns_lookup_at(const char* name, const uint8_t server[4], uint16_t qtype,
                         uint8_t* out, unsigned timeout_ms) {
    if (!dns_initialized || !name || !*name || !timeout_ms || timeout_ms > DNS_LOOKUP_MAX_MS)
        return ERR_INVAL;
    for (const char* p = name; *p; ++p) {
        char c = *p;
        if (c == '.' && (p == name || p[-1] == '.')) return ERR_INVAL;
        if (!(c == '.' || c == '-' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9'))) return ERR_INVAL;
    }
    uint16_t txid;
    random_get_bytes((uint8_t*)&txid, sizeof txid);
    uint8_t query[DNS_MAX_PACKET], answer[DNS_MAX_PACKET];
    int qlen = dns_build_query(query, sizeof query, name, qtype, txid);
    if (qlen < 0) return qlen;

    uint16_t port = 0;
    int ret = ERR_BUSY;
    for (int attempt = 0; attempt < 8; ++attempt) {
        random_get_bytes((uint8_t*)&port, sizeof port);
        port = (port & 0x3fff) | 0xc000;
        ret = udp_bind_endpoint(AF_INET, NULL, port, (int)timeout_ms, 0, 1);
        if (!ret) break;
    }
    if (ret) return ret;
    udp_endpoint_t* endpoint = udp_find_endpoint(AF_INET, port);
    if (!endpoint) return ERR_IO;
    uint64_t begin = hal_timer_get_ns();
    unsigned alias_budget = DNS_ALIAS_HOPS;
    uint8_t follow[DNS_WIRE_NAME_MAX];
    for (;;) {
        if ((hal_timer_get_ns() - begin) / 1000000 >= timeout_ms) { ret = ERR_TIMEOUT; break; }
        int follow_len = 0;
        /* Retransmit a dropped UDP request without restarting the caller's
         * deadline. Wrong-source or malformed replies cannot extend it. */
        ret=ERR_TIMEOUT;
        for (unsigned retry=0;retry<3;retry++) {
            uint64_t elapsed=(hal_timer_get_ns()-begin)/1000000;
            if (elapsed>=timeout_ms) break;
            uint64_t round_end=retry==2?timeout_ms:elapsed+(retry+1)*1800;
            if (round_end>timeout_ms) round_end=timeout_ms;
            int sent=udp_sendto(AF_INET,server,DNS_PORT,port,query,(uint32_t)qlen);
            if (sent<0) { ret=sent; break; }
            for (unsigned attempt=0;attempt<8;attempt++) {
                elapsed=(hal_timer_get_ns()-begin)/1000000;
                if (elapsed>=round_end) break;
                uint8_t source[16];
                int af;
                uint16_t source_port;
                int len=udp_endpoint_dequeue(endpoint,answer,sizeof answer,&af,source,
                                             &source_port,(int)(round_end-elapsed));
                if (len<0) { ret=len; break; }
                if (af!=AF_INET || source_port!=DNS_PORT || kmemcmp(source,server,4)) continue;
                int e=lookup_response(answer,len,query,qlen,qtype,out,follow,&follow_len,&alias_budget);
                if (e!=ERR_AGAIN) { ret=e; break; }
            }
            if (ret!=ERR_TIMEOUT) break;
        }
        if (ret == DNS_QUERY_TCP)
            ret = dns_over_tcp(server, query, qlen, qtype, out, follow, &follow_len,
                               &alias_budget, begin, timeout_ms);
        if (ret != DNS_QUERY_FOLLOW) break;
        /* This decoded wire name is capacity-bounded and already canonical.
         * Retain the original qtype/class, change the transaction ID. */
        random_get_bytes((uint8_t*)&txid, sizeof txid);
        query[0] = (uint8_t)(txid >> 8);
        query[1] = (uint8_t)txid;
        kmemcpy(query + 12, follow, (size_t)follow_len);
        qlen = 12 + follow_len;
        query[qlen++] = (uint8_t)(qtype >> 8);
        query[qlen++] = (uint8_t)qtype;
        query[qlen++] = 0;
        query[qlen++] = DNS_CLASS_IN;
    }
    udp_unbind_endpoint(endpoint);
    return ret;
}
