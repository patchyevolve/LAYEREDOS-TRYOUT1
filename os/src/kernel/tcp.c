#include "kernel.h"
#include "tcp.h"
#include "epoll.h"
#include "net.h"
#include "tcp_rx_internal.h"
#include "ipv4.h"
#include "ipv6.h"
#include "route.h"
#include "nic.h"
#include "ndp.h"
#include "eth.h"
#include "hal.h"
#include "sched.h"
#include "sync.h"
#include "net_ns.h"

#define tcp_initialized (get_current_ns()->tcp_initialized)
#define tcp_conns (get_current_ns()->tcp_conns)
#define tcp_ephemeral_port (get_current_ns()->tcp_ephemeral_port)
#define tcp_lock (get_current_ns()->tcp_lock)

static uint16_t tcp_htons(uint16_t v) { return __builtin_bswap16(v); }
static uint32_t tcp_htonl(uint32_t v) { return __builtin_bswap32(v); }

static uint32_t tcp_checksum_pseudo(const void* tcp_pkt, uint32_t tcp_len,
                                     const void* src, const void* dst,
                                     int af) {
    uint32_t sum = 0;
    const uint16_t* p;
    if (af == AF_INET) {
        p = (const uint16_t*)src;
        for (int i = 0; i < 2; i++) sum += tcp_htons(p[i]);
        p = (const uint16_t*)dst;
        for (int i = 0; i < 2; i++) sum += tcp_htons(p[i]);
        sum += (uint16_t)IPV4_PROTO_TCP;
        sum += (uint16_t)tcp_len;
    } else {
        p = (const uint16_t*)src;
        for (int i = 0; i < 8; i++) sum += tcp_htons(p[i]);
        p = (const uint16_t*)dst;
        for (int i = 0; i < 8; i++) sum += tcp_htons(p[i]);
        sum += tcp_len;
        sum += (uint16_t)IPV4_PROTO_TCP;
    }
    p = (const uint16_t*)tcp_pkt;
    for (uint32_t i = 0; i < tcp_len / 2; i++) sum += tcp_htons(p[i]);
    if (tcp_len & 1)
        sum += (uint16_t)((const uint8_t*)tcp_pkt)[tcp_len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return tcp_htons((~sum) & 0xFFFF);
}

static int tcp_accept_ready_locked(tcp_conn_t* c) {
    for (int i=0;i<c->accept_count;i++) {
        tcp_conn_t* child=c->accept_queue[(c->accept_head+i)%TCP_BACKLOG];
        if (child && child->used && (child->state==TCP_ESTABLISHED ||
                                    child->state==TCP_CLOSE_WAIT)) return 1;
    }
    return 0;
}

static int tcp_can_send_locked(const tcp_conn_t* c) {
    return c->used && (c->state==TCP_ESTABLISHED || c->state==TCP_CLOSE_WAIT);
}

static unsigned tcp_ready_flags_locked(tcp_conn_t* c) {
    if (c->state==TCP_LISTEN)
        return tcp_accept_ready_locked(c)?POLLIN:0;
    if (tcp_can_send_locked(c))
        return ((c->recv_done || c->state==TCP_CLOSE_WAIT)?POLLIN:0)|
               (!c->retrans_len && c->snd_wnd?POLLOUT:0);
    if (c->state==TCP_CLOSED && c->remote_port)
        return POLLIN|POLLOUT|POLLHUP|(c->closed?POLLERR:0);
    return 0;
}

static void tcp_refresh_ready_locked(tcp_conn_t* c) {
    unsigned next=tcp_ready_flags_locked(c);
    unsigned edge=next&~c->poll_flags;
    c->poll_flags=next;
    if (!edge) return;
    if (edge&POLLIN) ++c->poll_epochs[0];
    if (edge&POLLOUT) ++c->poll_epochs[1];
    if (edge&(POLLERR|POLLHUP)) ++c->poll_epochs[2];
    epoll_signal_source(c->poll_owner);
}

void tcp_conn_watch(tcp_conn_t* c,const void* owner) {
    if (!c) return;
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock,&flags);
    c->poll_owner=owner;
    tcp_refresh_ready_locked(c);
    spinlock_release(&tcp_lock,flags);
}

int tcp_conn_poll(tcp_conn_t* c,int events,int* ready,uint64_t* epochs) {
    if (!c) { *ready=POLLNVAL; return ERR_BADFD; }
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock,&flags);
    tcp_refresh_ready_locked(c);
    *ready=(int)c->poll_flags&(events|POLLERR|POLLHUP);
    if (epochs) for (unsigned i=0;i<3;i++) epochs[i]=c->poll_epochs[i];
    spinlock_release(&tcp_lock,flags);
    return ERR_OK;
}

static tcp_conn_t* tcp_find_tuple(int af,const void* src_ip,const void* dst_ip,
                                  uint16_t src_port,uint16_t dst_port) {
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        if (!tcp_conns[i].used) continue;
        if (tcp_conns[i].local_port != dst_port) continue;
        if (tcp_conns[i].state==TCP_LISTEN || tcp_conns[i].state==TCP_CLOSED) continue;
        if (tcp_conns[i].remote_port != src_port) continue;
        if (dst_ip && tcp_conns[i].af==af &&
            (af==AF_INET ? kmemcmp(tcp_conns[i].local_ip.v4.bytes,dst_ip,4) :
                           kmemcmp(tcp_conns[i].local_ip.v6,dst_ip,16))) continue;
        if (af == AF_INET) {
            if (tcp_conns[i].af == AF_INET) {
                if (!ipv4_addr_equal(tcp_conns[i].remote_ip.v4,
                                     *(const ipv4_addr_t*)src_ip)) continue;
            } else if (tcp_conns[i].af == AF_INET6 && !tcp_conns[i].ipv6only) {
                /* Dual-stack: check ::ffff:a.b.c.d mapping */
                uint8_t* v6 = tcp_conns[i].remote_ip.v6;
                if (v6[10] != 0xFF || v6[11] != 0xFF) continue;
                if (v6[12] != ((const uint8_t*)src_ip)[0] ||
                    v6[13] != ((const uint8_t*)src_ip)[1] ||
                    v6[14] != ((const uint8_t*)src_ip)[2] ||
                    v6[15] != ((const uint8_t*)src_ip)[3]) continue;
            } else {
                continue;
            }
        } else {
            if (tcp_conns[i].af != AF_INET6) continue;
            if (kmemcmp(tcp_conns[i].remote_ip.v6, src_ip, 16) != 0) continue;
        }
        return &tcp_conns[i];
    }
    return NULL;
}

tcp_conn_t* tcp_find_conn(int af,const void* src_ip,uint16_t src_port,uint16_t dst_port) {
    return tcp_find_tuple(af,src_ip,NULL,src_port,dst_port);
}

static tcp_conn_t* tcp_find_listener(uint16_t port, int af,const void* dst) {
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        if (!tcp_conns[i].used) continue;
        if (tcp_conns[i].state != TCP_LISTEN) continue;
        if (tcp_conns[i].local_port != port) continue;
        /* Address family matching:
         * - AF_INET6 listener with ipv6only=0 matches both families (dual-stack)
         * - AF_INET6 listener with ipv6only=1 matches only AF_INET6
         * - AF_INET listener matches only AF_INET */
        if (tcp_conns[i].af == AF_INET6 && tcp_conns[i].ipv6only && af == AF_INET)
            continue;
        if (tcp_conns[i].af == AF_INET && af == AF_INET6)
            continue;
        if (tcp_conns[i].bound_address &&
            (tcp_conns[i].af!=af || (af==AF_INET ?
                kmemcmp(tcp_conns[i].local_ip.v4.bytes,dst,4) :
                kmemcmp(tcp_conns[i].local_ip.v6,dst,16)))) continue;
        return &tcp_conns[i];
    }
    return NULL;
}

static int tcp_send_at(tcp_conn_t* conn, uint8_t flags,
                       const uint8_t* data, uint32_t len, uint32_t seq) {
    uint32_t total = TCP_HDR_LEN + len;
    uint8_t buf[total];
    tcp_hdr_t* hdr = (tcp_hdr_t*)buf;

    hdr->src_port = tcp_htons(conn->local_port);
    hdr->dst_port = tcp_htons(conn->remote_port);
    hdr->seq = tcp_htonl(seq);
    hdr->ack = tcp_htonl(conn->rcv_nxt);
    hdr->offset = 0x50;
    hdr->flags = flags;
    hdr->window = tcp_htons(conn->on_recv ? TCP_RECV_CAP : TCP_RECV_CAP - conn->recv_len);
    hdr->checksum = 0;
    hdr->urgent = 0;

    if (len > 0) kmemcpy(buf + TCP_HDR_LEN, data, len);

    if (conn->af == AF_INET) {
        hdr->checksum = tcp_checksum_pseudo(buf, total, &conn->local_ip.v4,
                                              &conn->remote_ip.v4, AF_INET);
        KDEBUG("[TCP] TX flags=%02x seq=%u ack=%u csum=%04x data=%u\n",
                flags, seq, conn->rcv_nxt, hdr->checksum, len);
        return ipv4_send_from(conn->local_ip.v4,conn->remote_ip.v4,IPV4_PROTO_TCP,buf,total);
    } else {
        hdr->checksum = tcp_checksum_pseudo(buf, total, conn->local_ip.v6,
                                              conn->remote_ip.v6, AF_INET6);
        return ipv6_send_from(conn->local_ip.v6,conn->remote_ip.v6,IPV6_NEXT_TCP,buf,total);
    }
}

static int tcp_send_pkt(tcp_conn_t* conn, uint8_t flags,
                        const uint8_t* data, uint32_t len) {
    return tcp_send_at(conn, flags, data, len, conn->snd_nxt);
}


static void tcp_ack_locked(tcp_conn_t* c,uint32_t ack,uint16_t window) {
    /* The sender admits at most one segment. Reject acknowledgments
     * outside that sequence interval even when sequence numbers wrap. */
    if ((int32_t)(ack-c->snd_una)<0 || (int32_t)(c->snd_nxt-ack)<0) return;
    int progressed=ack!=c->snd_una || c->snd_wnd!=window;
    c->snd_una=ack;
    c->snd_wnd=window;
    if (c->retrans_len && (int32_t)(ack-(c->retrans_seq+c->retrans_len))>=0) {
        c->retrans_len=0;
        c->rto_remaining=0;
        c->rto_ms=1000;
        progressed=1;
    }
    if (progressed && sched_running) sched_wake_timed(&c->retrans_len);
}

static void tcp_handle_common(int af, const void* src_ip, const void* dst_ip,
                               const uint8_t* data, uint32_t len) {
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);

    if (len < TCP_HDR_LEN) { spinlock_release(&tcp_lock, flags); return; }
    const tcp_hdr_t* hdr = (const tcp_hdr_t*)data;
    uint32_t hdr_len = (hdr->offset >> 4) * 4;
    if (hdr_len < TCP_HDR_LEN || hdr_len > len) { spinlock_release(&tcp_lock, flags); return; }
    uint16_t dst_port = tcp_htons(hdr->dst_port);
    uint16_t src_port = tcp_htons(hdr->src_port);
    uint32_t seq = tcp_htonl(hdr->seq);
    uint32_t ack = tcp_htonl(hdr->ack);
    uint8_t tcp_flags = hdr->flags;
    uint32_t payload_len = len - hdr_len;
    const uint8_t* payload = data + hdr_len;
    uint16_t window = tcp_htons(hdr->window);

    KDEBUG("[TCP RX] flags=%02x sport=%u dport=%u seq=%u ack=%u len=%u\n",
            tcp_flags, src_port, dst_port, seq, ack, payload_len);

    tcp_conn_t* conn = tcp_find_tuple(af,src_ip,dst_ip,src_port,dst_port);
    if (!conn) {
        /* Check for a LISTEN connection */
        tcp_conn_t* listener = tcp_find_listener(dst_port,af,dst_ip);
        if (listener && (tcp_flags & TCP_SYN)) {
            /* Accept new connection */
            tcp_conn_t* child = NULL;
            for (int i = 0; i < TCP_MAX_CONN; i++) {
                if (!tcp_conns[i].used) { child = &tcp_conns[i]; break; }
            }
            if (!child) {
                kprintf("[TCP] No connection slots for incoming\n");
                spinlock_release(&tcp_lock, flags);
                return;
            }
            child->used=1;
            child->poll_owner=NULL;
            child->poll_flags=0;
            for (unsigned i=0;i<3;i++) child->poll_epochs[i]=0;
            child->accept_parent=listener;
            child->af=af;
            child->state = TCP_SYN_RECEIVED;
            child->local_port = dst_port;
            child->remote_port = src_port;
            child->snd_una = 0;
            child->snd_wnd = TCP_WINDOW;
            child->rcv_nxt = seq + 1;
            child->iss = 0;
            child->irs = seq;
            child->closed = 0;
            child->bound_address = 0;
            if (af == AF_INET) {
                child->remote_ip.v4 = *(const ipv4_addr_t*)src_ip;
                child->local_ip.v4 = *(const ipv4_addr_t*)dst_ip;
            } else {
                kmemcpy(child->remote_ip.v6, src_ip, 16);
                kmemcpy(child->local_ip.v6, dst_ip, 16);
            }
            child->on_recv = NULL;
            child->on_close = NULL;
            child->on_connect = listener->on_connect;
            tcp_rx_clear(child);
            child->timewait_ms = 0;
            child->retrans_len = 0;
            child->rto_remaining = 0;
            child->rto_ms = 1000;
            child->fin_rto_remaining = 0;

            uint32_t iss;
            __asm__ volatile("rdtsc" : "=a"(iss) : : "edx");
            child->snd_nxt = iss + 1;
            child->iss = iss;

            /* Queue before sending so any final ACK is visible to accept. */
            if (listener->accept_count < TCP_BACKLOG) {
                listener->accept_queue[listener->accept_tail] = child;
                listener->accept_tail = (listener->accept_tail + 1) % TCP_BACKLOG;
                listener->accept_count++;
            } else {
                child->state=TCP_CLOSED;
                child->accept_parent=NULL;
                child->used=0;
                spinlock_release(&tcp_lock, flags);
                return;
            }
            /* IPv4/IPv6 neighbor resolution may poll RX, which can reenter
             * this handler. Never hold the transport lock across it. */
            spinlock_release(&tcp_lock, flags);
            tcp_send_at(child, TCP_SYN | TCP_ACK, NULL, 0, iss);
            return;
        }

        if ((tcp_flags & TCP_SYN) && dst_port < 49152) {
            kprintf("[TCP] Connection refused to port %u\n", dst_port);
            uint8_t rst_buf[TCP_HDR_LEN];
            tcp_hdr_t* rst = (tcp_hdr_t*)rst_buf;
            rst->src_port = tcp_htons(dst_port);
            rst->dst_port = tcp_htons(src_port);
            rst->seq = 0;
            rst->ack = tcp_htonl(seq + 1);
            rst->offset = 0x50;
            rst->flags = TCP_RST | TCP_ACK;
            rst->window = 0;
            rst->checksum = 0;
            rst->urgent = 0;
            if (af == AF_INET) {
                ipv4_addr_t my_ip4=*(const ipv4_addr_t*)dst_ip;
                rst->checksum = tcp_checksum_pseudo(rst_buf, TCP_HDR_LEN,
                                                     &my_ip4, src_ip, AF_INET);
                ipv4_send_from(my_ip4,*(const ipv4_addr_t*)src_ip,IPV4_PROTO_TCP,
                               rst_buf,TCP_HDR_LEN);
            } else {
                const uint8_t* my_ip6=dst_ip;
                rst->checksum = tcp_checksum_pseudo(rst_buf, TCP_HDR_LEN,
                                                     my_ip6, src_ip, AF_INET6);
                ipv6_send_from(my_ip6,src_ip,IPV6_NEXT_TCP,rst_buf,TCP_HDR_LEN);
            }
        }
        spinlock_release(&tcp_lock, flags);
        return;
    }

    /* Save callbacks before potentially releasing the lock */
    void (*on_connect_cb)(tcp_conn_t*) = NULL;
    void (*on_recv_cb)(tcp_conn_t*, const uint8_t*, uint32_t) = NULL;
    uint32_t recv_data_len = 0;
    uint8_t recv_copy[TCP_MSS];
    void (*on_close_cb)(tcp_conn_t*) = NULL;

    /* Generic RST handling for all states (except LISTEN).
       We keep used=1 so tcp_find_conn still finds this connection
       (needed for tcp_conn_connect's poll loop to detect the RST). */
    if (tcp_flags & TCP_RST) {
        if (conn->state != TCP_LISTEN) {
            on_close_cb = conn->on_close;
            conn->state = TCP_CLOSED;
            conn->closed=1;
            tcp_refresh_ready_locked(conn);
            if (conn->accept_parent) tcp_refresh_ready_locked(conn->accept_parent);
            if (sched_running) sched_wake_timed(conn);
        }
        spinlock_release(&tcp_lock, flags);
        if (on_close_cb) on_close_cb(conn);
        return;
    }

    /* Flag for SYN_RECEIVED data that must be processed after on_connect */
    int syn_recv_deferred = 0;

    switch (conn->state) {
    case TCP_SYN_SENT:
        if ((tcp_flags & TCP_SYN) && (tcp_flags & TCP_ACK)) {
            kprintf("[TCP] SYN+ACK check: ack=%u snd_nxt=%u seq=%u rcv_nxt=%u\n",
                    ack, conn->snd_nxt, seq, conn->rcv_nxt);
            if (ack == conn->snd_nxt) {
                conn->state=TCP_ESTABLISHED;
                conn->snd_una=ack;
                conn->snd_wnd=window;
                conn->rcv_nxt=seq+1;
                conn->irs = seq;
                tcp_send_pkt(conn, TCP_ACK, NULL, 0);
                kprintf("[TCP] Connection established (%s)\n",
                        af == AF_INET ? "IPv4" : "IPv6");
                if (sched_running) sched_wake_timed(conn);
                on_connect_cb = conn->on_connect;
            }
        }
        break;

    case TCP_SYN_RECEIVED:
        if ((tcp_flags & TCP_ACK) && ack == conn->snd_nxt) {
            conn->state=TCP_ESTABLISHED;
            conn->snd_una=ack;
            conn->snd_wnd=window;
            if (conn->accept_parent) {
                tcp_refresh_ready_locked(conn->accept_parent);
                if (sched_running) sched_wake_timed(conn->accept_parent);
            }
            kprintf("[TCP] Incoming connection established (%s)\n",
                    af == AF_INET ? "IPv4" : "IPv6");
            on_connect_cb = conn->on_connect;
            /* Don't goto process_established_data here — on_connect must
               be called first to set on_recv. Save data for later. */
            if (payload_len > 0) {
                uint32_t copy = payload_len < TCP_MSS ? payload_len : TCP_MSS;
                kmemcpy(recv_copy, payload, copy);
                recv_data_len = copy;
                unsigned advanced = tcp_rx_insert(conn, seq, payload, payload_len);
                tcp_send_pkt(conn, TCP_ACK, NULL, 0);
                if (advanced && sched_running) sched_wake_timed(conn);
                syn_recv_deferred = 1;
            }
        }
        break;

    case TCP_ESTABLISHED: {
        unsigned advanced = 0;
        if (conn->on_recv) {
            if (payload_len && seq == conn->rcv_nxt && payload_len <= sizeof recv_copy) {
                on_recv_cb = conn->on_recv;
                recv_data_len = payload_len;
                kmemcpy(recv_copy, payload, payload_len);
                conn->rcv_nxt += payload_len;
            }
        } else {
            if (tcp_flags & TCP_FIN) tcp_rx_note_fin(conn, seq + payload_len);
            if (payload_len) advanced = tcp_rx_insert(conn, seq, payload, payload_len);
        }
        int fin_ready = conn->on_recv
            ? ((tcp_flags & TCP_FIN) && seq + payload_len == conn->rcv_nxt)
            : tcp_rx_fin_ready(conn);
        if (fin_ready) {
            conn->rcv_nxt++;
            conn->recv_fin_pending = 0;
            conn->state = TCP_CLOSE_WAIT;
            kprintf("[TCP] FIN received, entering CLOSE_WAIT\n");
            on_close_cb = conn->on_close;
        }
        if ((advanced || fin_ready) && sched_running) sched_wake_timed(conn);
        if (payload_len || (tcp_flags & TCP_FIN)) tcp_send_pkt(conn, TCP_ACK, NULL, 0);
        if (tcp_flags&TCP_ACK) tcp_ack_locked(conn,ack,window);
        break;
    }

    case TCP_FIN_WAIT1:
    case TCP_FIN_WAIT2: {
        if (tcp_flags&TCP_ACK) tcp_ack_locked(conn,ack,window);
        int fin_acked = (tcp_flags & TCP_ACK) && ack == conn->snd_nxt;
        int fin_received = (tcp_flags & TCP_FIN) && seq + payload_len == conn->rcv_nxt;
        if (fin_acked) conn->fin_rto_remaining = 0;
        if (fin_received) {
            conn->rcv_nxt++;
            if (conn->state == TCP_FIN_WAIT2 || fin_acked) {
                conn->state = TCP_TIME_WAIT;
                conn->timewait_ms = 60000;
            } else {
                conn->state = TCP_CLOSING;
            }
            tcp_send_pkt(conn, TCP_ACK, NULL, 0);
        } else if (conn->state == TCP_FIN_WAIT1 && fin_acked) {
            conn->state = TCP_FIN_WAIT2;
            conn->timewait_ms = 60000;
        }
        break;
    }

    case TCP_CLOSE_WAIT:
        if (tcp_flags&TCP_ACK) tcp_ack_locked(conn,ack,window);
        if (tcp_flags & TCP_FIN) tcp_send_pkt(conn, TCP_ACK, NULL, 0);
        break;

    case TCP_CLOSING:
        if (tcp_flags&TCP_ACK) tcp_ack_locked(conn,ack,window);
        if ((tcp_flags & TCP_ACK) && ack == conn->snd_nxt) {
            conn->state = TCP_TIME_WAIT;
            conn->timewait_ms = 60000;
            conn->fin_rto_remaining = 0;
        }
        if (tcp_flags & TCP_FIN) tcp_send_pkt(conn, TCP_ACK, NULL, 0);
        break;

    case TCP_LAST_ACK:
        if (tcp_flags&TCP_ACK) tcp_ack_locked(conn,ack,window);
        if ((tcp_flags & TCP_ACK) && ack == conn->snd_nxt) {
            conn->state = TCP_CLOSED;
            if (!conn->poll_owner && !conn->accept_parent) conn->used=0;
            conn->fin_rto_remaining = 0;
            kprintf("[TCP] Connection closed\n");
        } else if (tcp_flags & TCP_FIN) {
            tcp_send_pkt(conn, TCP_ACK, NULL, 0);
        }
        break;

    case TCP_TIME_WAIT:
        if ((tcp_flags & TCP_FIN) && seq + payload_len + 1 == conn->rcv_nxt) {
            conn->timewait_ms = 60000;
            tcp_send_pkt(conn, TCP_ACK, NULL, 0);
        }
        break;

    default:
        break;
    }

    tcp_refresh_ready_locked(conn);
    spinlock_release(&tcp_lock,flags);

    /* Callbacks without the lock */
    if (on_connect_cb) on_connect_cb(conn);
    /* If SYN_RECEIVED carried data, process it now — on_connect has set on_recv */
    if (syn_recv_deferred) {
        void (*recv_cb)(tcp_conn_t*, const uint8_t*, uint32_t) = conn->on_recv;
        if (recv_cb) recv_cb(conn, recv_copy, recv_data_len);
    }
    if (on_close_cb) on_close_cb(conn);
    if (on_recv_cb) on_recv_cb(conn, recv_copy, recv_data_len);
}

static void tcp_ipv4_handler(ipv4_addr_t src, ipv4_addr_t dst,
                               uint8_t protocol,
                               const uint8_t* data, uint32_t len) {
    (void)protocol;
    tcp_handle_common(AF_INET, &src, &dst, data, len);
}

static void tcp_ipv6_handler(const uint8_t* src, const uint8_t* dst,
                               uint8_t next_header,
                               const uint8_t* data, uint32_t len) {
    (void)next_header;
    tcp_handle_common(AF_INET6, src, dst, data, len);
}

tcp_conn_t* tcp_listen(int af, uint16_t port,
                        void (*on_connect)(tcp_conn_t* conn)) {
    if (!tcp_initialized) return NULL;

    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);

    tcp_conn_t* conn = NULL;
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        if (!tcp_conns[i].used) { conn = &tcp_conns[i]; break; }
    }
    if (!conn) { spinlock_release(&tcp_lock, flags); return NULL; }

    conn->used = 1;
    conn->af = af;
    conn->state = TCP_LISTEN;
    conn->bound_address=0;
    kmemset(&conn->local_ip,0,sizeof conn->local_ip);
    conn->local_port = port;
    conn->on_connect = on_connect;
    conn->on_recv = NULL;
    conn->on_close = NULL;
    tcp_rx_clear(conn);

    spinlock_release(&tcp_lock, flags);
    kprintf("[TCP] Listening on port %u\n", port);
    return conn;
}

/* A scheduler sleep is a scheduling hint, not an elapsed-time counter.
 * Honor the socket's monotonic budget even when TSC-based sleeps wake
 * early, and wake promptly if the receive side completes the handshake. */
static int tcp_wait_connect(tcp_conn_t* c,int timeout_ms) {
    uint64_t now=hal_timer_get_ns();
    const uint64_t deadline=now+(timeout_ms>0?(uint64_t)timeout_ms*1000000ULL:0);
    uint64_t retry_ms=1000;
    uint64_t retry_at=now+retry_ms*1000000ULL;
    for (;;) {
        eth_rx_poll();
        cpu_flags_t flags;
        spinlock_acquire(&tcp_lock,&flags);
        if (!c->used || c->state==TCP_CLOSED) {
            spinlock_release(&tcp_lock,flags);
            return ERR_AGAIN;
        }
        if (c->state==TCP_ESTABLISHED || c->state==TCP_CLOSE_WAIT) {
            spinlock_release(&tcp_lock,flags);
            return ERR_OK;
        }
        now=hal_timer_get_ns();
        if (timeout_ms<=0 || sched_deadline_reached(now,deadline)) {
            spinlock_release(&tcp_lock,flags);
            return timeout_ms<=0?ERR_AGAIN:ERR_TIMEOUT;
        }
        if (c->state==TCP_SYN_SENT && sched_deadline_reached(now,retry_at)) {
            uint32_t seq=c->iss;
            retry_ms=retry_ms<4000?retry_ms*2:4000;
            retry_at=now+retry_ms*1000000ULL;
            spinlock_release(&tcp_lock,flags);
            (void)tcp_send_at(c,TCP_SYN,NULL,0,seq);
            continue;
        }
        /* Periodically service a polling adapter even if interrupts or
         * the normal NIC worker are unavailable. */
        uint64_t wake=now+10000000ULL;
        if (sched_deadline_reached(wake,deadline)) wake=deadline;
        if (sched_deadline_reached(wake,retry_at)) wake=retry_at;
        if (current_thread && sched_running) {
            int rc=sched_block_until_unlock(c,wake,&tcp_lock,flags);
            if (rc==ERR_TIMEOUT && wake==deadline) return ERR_TIMEOUT;
        } else {
            spinlock_release(&tcp_lock,flags);
            thread_sleep(1);
        }
    }
}

tcp_conn_t* tcp_connect(int af, const void* dst_ip, uint16_t dst_port,
                         uint16_t src_port, int timeout_ms) {
    if (!tcp_initialized) return NULL;

    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);

    tcp_conn_t* conn = NULL;
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        if (!tcp_conns[i].used) { conn = &tcp_conns[i]; break; }
    }
    if (!conn) { spinlock_release(&tcp_lock, flags); return NULL; }

    if (src_port == 0) src_port = tcp_ephemeral_port++;

    conn->used = 1;
    conn->af = af;
    conn->state = TCP_SYN_SENT;
    conn->local_port = src_port;
    conn->remote_port = dst_port;
    conn->snd_una = 0;
    conn->rcv_nxt = 0;
    conn->closed = 0;
    conn->on_recv = NULL;
    conn->on_close = NULL;
    tcp_rx_clear(conn);
    conn->on_connect = NULL;

    uint32_t iss;
    __asm__ volatile("rdtsc" : "=a"(iss) : : "edx");
    conn->iss = iss;
    conn->snd_nxt = iss+1;
    conn->bound_address=0;
    if (af == AF_INET) {
        conn->remote_ip.v4 = *(const ipv4_addr_t*)dst_ip;
        conn->local_ip.v4=ipv4_pick_source(conn->remote_ip.v4);
    } else {
        kmemcpy(conn->remote_ip.v6,dst_ip,16);
        ipv6_pick_source(conn->remote_ip.v6,conn->local_ip.v6);
    }

    spinlock_release(&tcp_lock,flags);
    int e=tcp_send_at(conn,TCP_SYN,NULL,0,iss);
    if (e!=ERR_OK) { tcp_conn_destroy(conn); return NULL; }
    kprintf("[TCP] SYN sent (ISS=%u), connection pending...\n", iss);

    if (timeout_ms <= 5000) timeout_ms = 30000;
    int result=tcp_wait_connect(conn,timeout_ms);
    if (result==ERR_OK) return conn;
    kputs(result==ERR_TIMEOUT?"[TCP] Connection timeout\n":"[TCP] Connection refused\n");
    tcp_conn_destroy(conn);
    return NULL;
}

static int send_segments(tcp_conn_t* c,const uint8_t* data,uint32_t len,int nonblock) {
    if (!c) return ERR_INVAL;
    if (!len) return 0;
    const uint64_t deadline=hal_timer_get_ns()+
        (uint64_t)(c->send_timeout>0?c->send_timeout:5000)*1000000ULL;
    uint32_t done=0;
    while (done<len) {
        eth_rx_poll();
        cpu_flags_t flags;
        spinlock_acquire(&tcp_lock,&flags);
        if (!tcp_can_send_locked(c)) {
            spinlock_release(&tcp_lock,flags);
            return done?(int)done:ERR_NOTCONN;
        }
        if (c->retrans_len || !c->snd_wnd) {
            uint64_t now=hal_timer_get_ns();
            if (nonblock || sched_deadline_reached(now,deadline)) {
                spinlock_release(&tcp_lock,flags);
                return done?(int)done:(nonblock?ERR_AGAIN:ERR_TIMEOUT);
            }
            uint64_t wake=now+10000000ULL;
            if (sched_deadline_reached(wake,deadline)) wake=deadline;
            if (current_thread && sched_running) {
                int rc=sched_block_until_unlock(&c->retrans_len,wake,&tcp_lock,flags);
                if (rc==ERR_TIMEOUT && wake==deadline) return done?(int)done:ERR_TIMEOUT;
            } else {
                spinlock_release(&tcp_lock,flags);
                thread_sleep(1);
            }
            continue;
        }
        unsigned headers=c->af==AF_INET?IPV4_HDR_LEN:IPV6_HDR_LEN;
        uint32_t limit=ETH_MTU-headers-TCP_HDR_LEN;
        if (limit>c->snd_wnd) limit=c->snd_wnd;
        uint32_t size=len-done<limit?len-done:limit;
        uint32_t seq=c->snd_nxt;
        /* Reserve sequence and retry bytes before dropping the lock.
         * A fast peer can ACK before tcp_send_at returns. */
        c->snd_nxt=seq+size;
        c->retrans_seq=seq;
        c->retrans_len=size;
        kmemcpy(c->retrans_buf,data+done,size);
        c->rto_ms=1000;
        c->rto_remaining=1000;
        tcp_refresh_ready_locked(c);
        spinlock_release(&tcp_lock,flags);
        int ret=tcp_send_at(c,TCP_ACK|(done+size==len?TCP_PSH:0),data+done,size,seq);
        if (ret!=ERR_OK) {
            spinlock_acquire(&tcp_lock,&flags);
            if (c->retrans_seq==seq && c->retrans_len==size && c->snd_nxt==seq+size &&
                (int32_t)(c->snd_una-seq)<=0) {
                c->snd_nxt=seq;
                c->retrans_len=0;
                c->rto_remaining=0;
                tcp_refresh_ready_locked(c);
                if (sched_running) sched_wake_timed(&c->retrans_len);
                spinlock_release(&tcp_lock,flags);
                return done?(int)done:ret;
            }
            spinlock_release(&tcp_lock,flags);
        }
        done+=size;
    }
    return (int)done;
}

int tcp_send(tcp_conn_t* c,const uint8_t* data,uint32_t len) {
    return send_segments(c,data,len,0);
}

int tcp_conn_send_mode(tcp_conn_t* c,const uint8_t* data,uint32_t len,int nonblock) {
    return send_segments(c,data,len,nonblock);
}

int tcp_close(tcp_conn_t* conn) {
    if (!conn || !conn->used) return ERR_INVAL;

    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);

    conn->poll_owner=NULL;
    if (conn->state==TCP_LISTEN) {
        for (int i=0;i<conn->accept_count;i++) {
            int pos=(conn->accept_head+i)%TCP_BACKLOG;
            tcp_conn_t* child=conn->accept_queue[pos];
            conn->accept_queue[pos]=NULL;
            if (!child || child->accept_parent!=conn) continue;
            child->accept_parent=NULL;
            child->state=TCP_TIME_WAIT;
            child->timewait_ms=1000; /* keep the slot past an in-flight SYN reply */
        }
        conn->accept_count=0;
    }
    if (conn->state == TCP_ESTABLISHED || conn->state == TCP_CLOSE_WAIT) {
        conn->state = conn->state == TCP_ESTABLISHED ?
                      TCP_FIN_WAIT1 : TCP_LAST_ACK;
        uint32_t fin_seq = conn->snd_nxt++;
        conn->fin_rto_remaining = 1000;
        spinlock_release(&tcp_lock, flags);
        tcp_send_at(conn, TCP_FIN | TCP_ACK, NULL, 0, fin_seq);
        return ERR_OK;
    }

    conn->state = TCP_CLOSED;
    conn->used = 0;
    spinlock_release(&tcp_lock, flags);
    return ERR_OK;
}

void tcp_tick(void) {
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        tcp_conn_t* c = &tcp_conns[i];
        if (!c->used) continue;

        /* TIME_WAIT 2MSL timer */
        if (c->state == TCP_TIME_WAIT || c->state == TCP_FIN_WAIT2) {
            if (c->timewait_ms <= 10) {
                c->state=TCP_CLOSED;
                tcp_refresh_ready_locked(c);
                if (!c->poll_owner && !c->accept_parent) c->used=0;
            } else {
                c->timewait_ms -= 10;
            }
            continue;
        }

        /* Data retransmission RTO */
        if (c->retrans_len && (tcp_can_send_locked(c) || c->state==TCP_FIN_WAIT1 ||
                               c->state==TCP_LAST_ACK || c->state==TCP_CLOSING)) {
            if (c->rto_remaining <= 10) {
                uint8_t rbuf[TCP_MSS];
                uint32_t rlen = c->retrans_len;
                uint32_t rseq = c->retrans_seq;
                kmemcpy(rbuf, c->retrans_buf, rlen);
                c->rto_ms = (c->rto_ms * 2 > 60000) ? 60000 : c->rto_ms * 2;
                c->rto_remaining = c->rto_ms;

                spinlock_release(&tcp_lock, flags);
                /* Retry the saved range, not the next unsent sequence.
                 * A timeout never moves the sender's sequence frontier. */
                tcp_send_at(c,TCP_ACK|TCP_PSH,rbuf,rlen,rseq);
                spinlock_acquire(&tcp_lock,&flags);
            } else {
                c->rto_remaining -= 10;
            }
        }

        /* FIN retransmission */
        if ((c->state == TCP_FIN_WAIT1 || c->state == TCP_LAST_ACK || c->state == TCP_CLOSING) &&
            c->fin_rto_remaining > 0) {
            if (c->fin_rto_remaining <= 10) {
                c->fin_rto_ms = (c->fin_rto_ms * 2 > 60000) ? 60000 : (c->fin_rto_ms ? c->fin_rto_ms * 2 : 2000);
                c->fin_rto_remaining = c->fin_rto_ms;

                uint32_t fin_seq = c->snd_nxt - 1;
                spinlock_release(&tcp_lock, flags);
                tcp_send_at(c, TCP_FIN | TCP_ACK, NULL, 0, fin_seq);
                spinlock_acquire(&tcp_lock, &flags);
            } else {
                c->fin_rto_remaining -= 10;
            }
        }
    }
    spinlock_release(&tcp_lock, flags);
}

void tcp_init(void) {
    if (tcp_initialized) return;

    spinlock_init(&tcp_lock, "tcp");
    tcp_ephemeral_port = 49152;
    ipv4_register_handler(IPV4_PROTO_TCP, tcp_ipv4_handler);
    ipv6_register_handler(IPV6_NEXT_TCP, tcp_ipv6_handler);
    kprintf("[TCP] Initialized\n");

    tcp_initialized = 1;
}

/* ---- Stable transport API ---- */

tcp_conn_t* tcp_conn_create(int af) {
    if (!tcp_initialized) return NULL;
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        if (!tcp_conns[i].used) {
            kmemset(&tcp_conns[i], 0, sizeof(tcp_conn_t));
            tcp_conns[i].used = 1;
            tcp_conns[i].af = af;
            tcp_conns[i].state = TCP_CLOSED;
            tcp_conns[i].recv_timeout = 5000;
            tcp_conns[i].send_timeout = 5000;
            spinlock_release(&tcp_lock, flags);
            return &tcp_conns[i];
        }
    }
    spinlock_release(&tcp_lock, flags);
    return NULL;
}

void tcp_conn_destroy(tcp_conn_t* c) {
    if (!c) return;
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);
    c->state=TCP_CLOSED;
    tcp_refresh_ready_locked(c);
    c->poll_owner=NULL;
    c->used=0;
    if (sched_running) sched_wake_timed(c);
    spinlock_release(&tcp_lock, flags);
}

int tcp_conn_bind(tcp_conn_t* c,uint16_t port,int ipv6only) {
    return tcp_conn_bind_addr(c,port,ipv6only,NULL);
}

int tcp_conn_bind_addr(tcp_conn_t* c,uint16_t port,int ipv6only,const uint8_t* address) {
    if (!c || !c->used || !port) return ERR_INVAL;
    const uint8_t zero[16]={0};
    unsigned width=c->af==AF_INET ? 4 : 16;
    int specific=address && kmemcmp(address,zero,width);
    if (specific && c->af==AF_INET) {
        ipv4_addr_t ip;
        kmemcpy(ip.bytes,address,4);
        if (!ipv4_is_loopback(ip) && !ipv4_addr_equal(ip,ipv4_get_addr())) return ERR_INVAL;
    } else if (specific && !ipv6_owns_address(address)) return ERR_INVAL;
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);

    /* Check same-family conflict */
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        if (i != (int)(c - tcp_conns) && tcp_conns[i].used &&
            tcp_conns[i].local_port == port &&
            tcp_conns[i].state != TCP_CLOSED &&
            tcp_conns[i].af == c->af) {
            spinlock_release(&tcp_lock, flags);
            return ERR_BUSY;
        }
    }

    /* Cross-family conflict: dual-stack IPv6 conflicts with IPv4 on same port */
    if (c->af == AF_INET6 && !ipv6only) {
        for (int i = 0; i < TCP_MAX_CONN; i++) {
            if (tcp_conns[i].used &&
                tcp_conns[i].af == AF_INET &&
                tcp_conns[i].local_port == port &&
                tcp_conns[i].state != TCP_CLOSED) {
                spinlock_release(&tcp_lock, flags);
                return ERR_BUSY;
            }
        }
    }
    if (c->af == AF_INET) {
        for (int i = 0; i < TCP_MAX_CONN; i++) {
            if (tcp_conns[i].used &&
                tcp_conns[i].af == AF_INET6 &&
                tcp_conns[i].local_port == port &&
                tcp_conns[i].state != TCP_CLOSED &&
                !tcp_conns[i].ipv6only) {
                spinlock_release(&tcp_lock, flags);
                return ERR_BUSY;
            }
        }
    }

    c->local_port = port;
    c->ipv6only = ipv6only;
    c->bound_address=specific;
    kmemcpy(&c->local_ip,specific?address:zero,width);
    spinlock_release(&tcp_lock, flags);
    return ERR_OK;
}

int tcp_conn_connect(tcp_conn_t* c, const void* dst_ip,
                     uint16_t dst_port, int timeout_ms) {
    if (!c || !c->used) return ERR_INVAL;

    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);

    if (c->local_port == 0)
        c->local_port = tcp_ephemeral_port++;
    c->state=TCP_SYN_SENT;
    c->closed=0;
    tcp_refresh_ready_locked(c);
    c->remote_port = dst_port;
    if (c->af == AF_INET) {
        c->remote_ip.v4 = *(const ipv4_addr_t*)dst_ip;
        if (!c->bound_address) c->local_ip.v4=ipv4_pick_source(c->remote_ip.v4);
    } else {
        kmemcpy(c->remote_ip.v6, dst_ip, 16);
        if (!c->bound_address) ipv6_pick_source(c->remote_ip.v6,c->local_ip.v6);
    }

    uint32_t iss;
    __asm__ volatile("rdtsc" : "=a"(iss) : : "edx");
    c->iss = iss;
    c->snd_nxt = iss+1;

    spinlock_release(&tcp_lock, flags);
    int e=tcp_send_at(c,TCP_SYN,NULL,0,iss);
    spinlock_acquire(&tcp_lock,&flags);
    if (e!=ERR_OK || !c->used) {
        c->state=TCP_CLOSED;
        c->closed=1;
        tcp_refresh_ready_locked(c);
        if (!c->poll_owner) c->used=0;
        spinlock_release(&tcp_lock,flags);
        return e?e:ERR_AGAIN;
    }

    spinlock_release(&tcp_lock, flags);
    kprintf("[TCP] SYN sent (ISS=%u), connection pending...\n", iss);

    if (c->af==AF_INET6 && timeout_ms>0 && timeout_ms<30000) timeout_ms=30000;
    return tcp_wait_connect(c,timeout_ms);
}

int tcp_conn_listen(tcp_conn_t* c, uint16_t port) {
    if (!c || !c->used) return ERR_INVAL;
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);
    c->state = TCP_LISTEN;
    c->local_port = port;
    c->accept_head = 0;
    c->accept_tail = 0;
    c->accept_count=0;
    tcp_refresh_ready_locked(c);
    spinlock_release(&tcp_lock,flags);
    kprintf("[TCP] Listening on port %u\n", port);
    return ERR_OK;
}

static tcp_conn_t* tcp_accept_take_locked(tcp_conn_t* listener) {
    for (int i=0;i<listener->accept_count;) {
        int pos=(listener->accept_head+i)%TCP_BACKLOG;
        tcp_conn_t* child=listener->accept_queue[pos];
        int ready=child && child->used && (child->state==TCP_ESTABLISHED ||
                                           child->state==TCP_CLOSE_WAIT);
        int dropped=!child || !child->used || child->state==TCP_CLOSED;
        if (!ready && !dropped) { i++; continue; }
        for (int j=i+1;j<listener->accept_count;j++)
            listener->accept_queue[(listener->accept_head+j-1)%TCP_BACKLOG]=
                listener->accept_queue[(listener->accept_head+j)%TCP_BACKLOG];
        listener->accept_count--;
        listener->accept_tail=(listener->accept_head+listener->accept_count)%TCP_BACKLOG;
        listener->accept_queue[listener->accept_tail]=NULL;
        if (child) {
            child->accept_parent=NULL;
            if (dropped) child->used=0;
        }
        if (ready) return child;
    }
    return NULL;
}

tcp_conn_t* tcp_conn_accept(tcp_conn_t* listener,int timeout_ms) {
    if (!listener) return NULL;
    const uint64_t deadline=hal_timer_get_ns()+
        (timeout_ms>0?(uint64_t)timeout_ms*1000000ULL:0);
    for (;;) {
        eth_rx_poll();
        cpu_flags_t flags;
        spinlock_acquire(&tcp_lock,&flags);
        if (!listener->used || listener->state!=TCP_LISTEN) {
            spinlock_release(&tcp_lock,flags);
            return NULL;
        }
        tcp_conn_t* child=tcp_accept_take_locked(listener);
        tcp_refresh_ready_locked(listener);
        uint64_t now=hal_timer_get_ns();
        if (child || timeout_ms<=0 || sched_deadline_reached(now,deadline)) {
            spinlock_release(&tcp_lock,flags);
            return child;
        }
        uint64_t wake=now+10000000ULL;
        if (sched_deadline_reached(wake,deadline)) wake=deadline;
        if (current_thread && sched_running)
            (void)sched_block_until_unlock(listener,wake,&tcp_lock,flags);
        else {
            spinlock_release(&tcp_lock,flags);
            thread_sleep(1);
        }
    }
}

int tcp_conn_send(tcp_conn_t* c, const uint8_t* data, uint32_t len) {
    return tcp_send(c, data, len);
}

int tcp_conn_recv(tcp_conn_t* c, uint8_t* buf, uint32_t size, int timeout_ms) {
    if (!c) return ERR_INVAL;
    if (!size) return 0;
    uint64_t deadline = hal_timer_get_ns() +
        (timeout_ms > 0 ? (uint64_t)timeout_ms * 1000000ULL : 0);
    for (;;) {
        eth_rx_poll();
        cpu_flags_t flags;
        spinlock_acquire(&tcp_lock, &flags);
        if (!c->used || (c->state != TCP_ESTABLISHED && c->state != TCP_CLOSE_WAIT)) {
            int error = c->used ? ERR_AGAIN : ERR_INVAL;
            spinlock_release(&tcp_lock, flags);
            return error;
        }
        if (c->recv_done) {
            unsigned copy=tcp_rx_take(c,buf,size);
            tcp_refresh_ready_locked(c);
            if (copy && c->state == TCP_ESTABLISHED) tcp_send_pkt(c, TCP_ACK, NULL, 0);
            spinlock_release(&tcp_lock, flags);
            return (int)copy;
        }
        if (c->state == TCP_CLOSE_WAIT) {
            spinlock_release(&tcp_lock, flags);
            return 0;
        }
        uint64_t now = hal_timer_get_ns();
        if (sched_deadline_reached(now, deadline)) {
            spinlock_release(&tcp_lock, flags);
            return timeout_ms<=0?ERR_AGAIN:ERR_TIMEOUT;
        }
        /* Publish the wait before releasing tcp_lock. The periodic
         * fallback still drives RX during early boot or on a polled NIC. */
        uint64_t wake = now + 10000000ULL;
        if (sched_deadline_reached(wake, deadline)) wake = deadline;
        if (current_thread && sched_running) {
            sched_block_until_unlock(c, wake, &tcp_lock, flags);
        } else {
            spinlock_release(&tcp_lock, flags);
            thread_sleep(1);
        }
    }
}

int tcp_conn_get_state(tcp_conn_t* c) {
    if (!c || !c->used) return TCP_CLOSED;
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);
    int st = c->state;
    spinlock_release(&tcp_lock, flags);
    return st;
}

int tcp_conn_close(tcp_conn_t* c) {
    return tcp_close(c);
}

#ifdef NET_SELF_TEST
tcp_conn_t* tcp_test_add_conn(int af, const void* remote_ip,
                              uint16_t remote_port, uint16_t local_port) {
    cpu_flags_t flags;
    spinlock_acquire(&tcp_lock, &flags);
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        if (!tcp_conns[i].used) {
            tcp_conns[i].used = 1;
            tcp_conns[i].af = af;
            tcp_conns[i].state = TCP_SYN_SENT;
            tcp_conns[i].local_port = local_port;
            tcp_conns[i].remote_port = remote_port;
            if (af == AF_INET)
                tcp_conns[i].remote_ip.v4 = *(const ipv4_addr_t*)remote_ip;
            else
                kmemcpy(tcp_conns[i].remote_ip.v6, remote_ip, 16);
            spinlock_release(&tcp_lock, flags);
            return &tcp_conns[i];
        }
    }
    spinlock_release(&tcp_lock, flags);
    return NULL;
}
#endif
