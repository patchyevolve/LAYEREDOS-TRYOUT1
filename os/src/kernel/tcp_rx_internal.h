#ifndef TCP_RX_INTERNAL_H
#define TCP_RX_INTERNAL_H
#include "kernel.h"
#include "tcp.h"

/* All updates are under the TCP lock. recv_len covers the contiguous
 * unread prefix; the bitmap describes sparse bytes beyond that prefix.
 * Slots are relative to the read head, not the absolute TCP sequence,
 * so counter wrap cannot alias occupied bytes. */
_Static_assert((TCP_RECV_CAP & (TCP_RECV_CAP - 1)) == 0, "power-of-two TCP RX ring");
#define TCP_RX_MASK (TCP_RECV_CAP - 1U)

static inline void tcp_rx_clear(tcp_conn_t* c) {
    c->recv_head = 0;
    c->recv_len = 0;
    c->recv_done = 0;
    c->recv_fin_pending = 0;
    c->recv_fin_seq = 0;
    kmemset(c->recv_bitmap, 0, sizeof(c->recv_bitmap));
}

static inline int tcp_rx_present(const tcp_conn_t* c, unsigned slot) {
    return c->recv_bitmap[slot >> 3] & (1U << (slot & 7U));
}

static inline void tcp_rx_note_fin(tcp_conn_t* c, uint32_t seq) {
    /* Ignore a duplicate FIN behind rcv_nxt or one outside the window. */
    if (!c->recv_fin_pending && seq - c->rcv_nxt <= TCP_RECV_CAP - c->recv_len) {
        c->recv_fin_seq = seq;
        c->recv_fin_pending = 1;
    }
}

static inline int tcp_rx_fin_ready(const tcp_conn_t* c) {
    return c->recv_fin_pending && c->recv_fin_seq == c->rcv_nxt;
}

static inline unsigned tcp_rx_insert(tcp_conn_t* c, uint32_t seq, const uint8_t* data,
                                     unsigned length) {
    int32_t signed_off = (int32_t)(seq - c->rcv_nxt);
    if (signed_off < 0) {
        unsigned duplicate = c->rcv_nxt - seq;
        if (duplicate >= length) return 0;
        data += duplicate;
        length -= duplicate;
        signed_off = 0;
    }
    unsigned off = (unsigned)signed_off;
    unsigned room = TCP_RECV_CAP - c->recv_len;
    if (c->recv_fin_pending && c->recv_fin_seq - c->rcv_nxt < room)
        room = c->recv_fin_seq - c->rcv_nxt;
    if (off >= room) return 0;
    if (length > room - off) length = room - off;

    unsigned tail = (c->recv_head + c->recv_len) & TCP_RX_MASK;
    for (unsigned i = 0; i < length; i++) {
        unsigned slot = (tail + off + i) & TCP_RX_MASK;
        if (!tcp_rx_present(c, slot)) {
            c->recv_buf[slot] = data[i];
            c->recv_bitmap[slot >> 3] |= (uint8_t)(1U << (slot & 7U));
        }
    }

    unsigned advanced = 0;
    while (advanced < room && tcp_rx_present(c, tail)) {
        c->recv_bitmap[tail >> 3] &= (uint8_t)~(1U << (tail & 7U));
        tail = (tail + 1U) & TCP_RX_MASK;
        advanced++;
    }
    c->recv_len += advanced;
    c->rcv_nxt += advanced;
    c->recv_done = c->recv_len != 0;
    return advanced;
}

static inline unsigned tcp_rx_take(tcp_conn_t* c, uint8_t* out, unsigned size) {
    unsigned n = size < c->recv_len ? size : c->recv_len;
    unsigned first = TCP_RECV_CAP - c->recv_head;
    if (first > n) first = n;
    kmemcpy(out, c->recv_buf + c->recv_head, first);
    if (first < n) kmemcpy(out + first, c->recv_buf, n - first);
    c->recv_head = (c->recv_head + n) & TCP_RX_MASK;
    c->recv_len -= n;
    c->recv_done = c->recv_len != 0;
    return n;
}

#endif
