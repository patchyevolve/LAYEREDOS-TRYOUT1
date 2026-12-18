#include "kernel.h"
#include "loopback.h"
#include "work.h"

#define LOOPBACK_SLOTS 32U
#define LOOPBACK_BUDGET 16U
typedef struct {
    loopback_rx_t receive;
    uint8_t src[16], dst[16], protocol;
    uint32_t length;
    uint8_t data[LOOPBACK_MTU];
} loopback_packet_t;

static loopback_packet_t packets[LOOPBACK_SLOTS];
static unsigned head, tail, count;
static int online;
static spinlock_t packet_lock;

/* Do not call the transport recursively from a send. It may already hold
 * its own lock. Consume one bounded batch without holding packet_lock when
 * dispatching so receive/ACK callbacks can enqueue in turn. */
static void drain_packets(void* unused);
static work_item_t receiver={.func=drain_packets};

static void drain_packets(void* unused) {
    (void)unused;
    for (unsigned i=0;i<LOOPBACK_BUDGET;i++) {
        loopback_packet_t packet;
        cpu_flags_t flags;
        spinlock_acquire(&packet_lock,&flags);
        if (!count) { spinlock_release(&packet_lock,flags); return; }
        const loopback_packet_t* next=&packets[head];
        packet.receive=next->receive;
        packet.length=next->length;
        packet.protocol=next->protocol;
        kmemcpy(packet.src,next->src,sizeof packet.src);
        kmemcpy(packet.dst,next->dst,sizeof packet.dst);
        kmemcpy(packet.data,next->data,packet.length);
        head=(head+1)%LOOPBACK_SLOTS;
        count--;
        spinlock_release(&packet_lock,flags);
        packet.receive(packet.src,packet.dst,packet.protocol,packet.data,packet.length);
    }
    (void)work_queue_schedule(&system_wq,&receiver);
}

void loopback_init(void) {
    if (!system_wq.worker) return;
    spinlock_init(&packet_lock,"loopback");
    __atomic_store_n(&online,1,__ATOMIC_RELEASE);
}

int loopback_online(void) { return __atomic_load_n(&online,__ATOMIC_ACQUIRE); }

int loopback_enqueue(loopback_rx_t receive,unsigned width,const uint8_t* src,
                     const uint8_t* dst,uint8_t protocol,const uint8_t* data,
                     uint32_t length) {
    if (!loopback_online()) return ERR_NOSYS;
    if (!receive || (width!=4 && width!=16) || length>LOOPBACK_MTU ||
        (length && !data)) return ERR_INVAL;
    cpu_flags_t flags;
    spinlock_acquire(&packet_lock,&flags);
    if (count==LOOPBACK_SLOTS) { spinlock_release(&packet_lock,flags); return ERR_AGAIN; }
    loopback_packet_t* packet=&packets[tail];
    packet->receive=receive;
    packet->protocol=protocol;
    packet->length=length;
    kmemcpy(packet->src,src,width);
    kmemcpy(packet->dst,dst,width);
    if (length) kmemcpy(packet->data,data,length);
    tail=(tail+1)%LOOPBACK_SLOTS;
    count++;
    spinlock_release(&packet_lock,flags);
    return work_queue_schedule(&system_wq,&receiver);
}
