/* Host-only deterministic check of the same RX reassembly helpers used by TCP. */
#include "tcp_rx_internal.h"

void* kmemcpy(void* to, const void* from, size_t len) {
    uint8_t* d=to; const uint8_t* s=from;
    for (size_t i=0;i<len;i++) d[i]=s[i];
    return to;
}
void* kmemset(void* out, int value, size_t len) {
    uint8_t* p=out;
    for (size_t i=0;i<len;i++) p[i]=(uint8_t)value;
    return out;
}
static int equal(const uint8_t* a, const char* b, unsigned n) {
    for (unsigned i=0;i<n;i++) if (a[i]!=(uint8_t)b[i]) return 0;
    return 1;
}
static tcp_conn_t c;
static uint8_t input[TCP_RECV_CAP], output[TCP_RECV_CAP];
#define REQUIRE(ok) do { if (!(ok)) return __LINE__; } while (0)

int main(void) {
    tcp_rx_clear(&c);
    c.rcv_nxt=100;
    REQUIRE(tcp_rx_insert(&c,104,(const uint8_t*)"EFGH",4)==0 && !c.recv_done);
    tcp_rx_note_fin(&c,108);
    REQUIRE(!tcp_rx_fin_ready(&c));
    REQUIRE(tcp_rx_insert(&c,102,(const uint8_t*)"CDx",3)==0 && c.rcv_nxt==100);
    REQUIRE(tcp_rx_insert(&c,100,(const uint8_t*)"AB",2)==8);
    REQUIRE(tcp_rx_fin_ready(&c) && c.recv_done && c.rcv_nxt==108);
    REQUIRE(tcp_rx_take(&c,output,3)==3 && equal(output,"ABC",3));
    REQUIRE(tcp_rx_take(&c,output,8)==5 && equal(output,"DEFGH",5) && !c.recv_done);

    tcp_rx_clear(&c);
    c.recv_head=TCP_RECV_CAP-2;
    c.rcv_nxt=0xfffffffcU;
    REQUIRE(tcp_rx_insert(&c,0,(const uint8_t*)"efgh",4)==0);
    REQUIRE(tcp_rx_insert(&c,0xfffffffaU,(const uint8_t*)"xxabcd",6)==8);
    REQUIRE(c.rcv_nxt==4 && tcp_rx_take(&c,output,8)==8 && equal(output,"abcdefgh",8));
    REQUIRE(tcp_rx_insert(&c,0,(const uint8_t*)"efgh",4)==0 && !c.recv_done);

    tcp_rx_clear(&c);
    c.rcv_nxt=123;
    REQUIRE(tcp_rx_insert(&c,123+TCP_RECV_CAP,(const uint8_t*)"x",1)==0);
    REQUIRE(tcp_rx_insert(&c,123+TCP_RECV_CAP-2,(const uint8_t*)"XYZ",3)==0);
    kmemset(input,'a',sizeof(input));
    REQUIRE(tcp_rx_insert(&c,123,input,sizeof(input))==TCP_RECV_CAP);
    REQUIRE(c.recv_len==TCP_RECV_CAP && tcp_rx_take(&c,output,sizeof(output))==TCP_RECV_CAP);
    for (unsigned i=0;i<TCP_RECV_CAP-2;i++) REQUIRE(output[i]=='a');
    REQUIRE(output[TCP_RECV_CAP-2]=='X' && output[TCP_RECV_CAP-1]=='Y');

    tcp_rx_clear(&c);
    c.rcv_nxt=320;
    tcp_rx_note_fin(&c,323);
    REQUIRE(tcp_rx_insert(&c,320,(const uint8_t*)"byeIgnored",10)==3);
    REQUIRE(tcp_rx_fin_ready(&c) && tcp_rx_take(&c,output,10)==3 && equal(output,"bye",3));
    return 0;
}
