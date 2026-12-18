#include <dns_client.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
    int lease = argc == 2 && !strcmp(argv[1], "lease");
    const uint8_t resolver[4] = {10, 0, 2, 53}, want[4] = {192, 0, 2, 42};
    uint8_t found[4];
    int ret = lease ? dns_lookup4("service.test", found, 3000)
                    : dns_lookup4_at("service.test", resolver, found, 3000);
    if (ret || memcmp(want, found, 4)) {
        printf("DNS-GATE answer failed errno=%d\n", errno);
        return 1;
    }
    ret = lease ? dns_lookup4("missing.test", found, 3000)
                : dns_lookup4_at("missing.test", resolver, found, 3000);
    if (!ret || errno != ENOENT) {
        printf("DNS-GATE negative failed errno=%d\n", errno);
        return 2;
    }
    if (!lease && (!dns_lookup4("service.test", found, 3000) || errno != ENOENT)) {
        puts("DNS-GATE no-lease check failed");
        return 3;
    }
    ret = lease ? dns_lookup4("AlIaS.TeSt", found, 3000)
                : dns_lookup4_at("AlIaS.TeSt", resolver, found, 3000);
    if (ret || memcmp(want, found, 4)) {
        printf("DNS-GATE alias chain failed errno=%d\n", errno);
        return 4;
    }
    puts("DNS-GATE alias chain PASS");
    const uint8_t want6[16] = {0x20,1,0x0d,0xb8,0,0,0,0,0,0,0,0,0,0,0,0x42};
    uint8_t found6[16];
    ret = lease ? dns_lookup6("AlIaS.TeSt", found6, 3000)
                : dns_lookup6_at("AlIaS.TeSt", resolver, found6, 3000);
    if (ret || memcmp(want6, found6, 16)) {
        printf("DNS-GATE AAAA failed errno=%d\n", errno);
        return 5;
    }
    puts("DNS-GATE AAAA PASS");
    ret = lease ? dns_lookup6("follow.test", found6, 3000)
                : dns_lookup6_at("follow.test", resolver, found6, 3000);
    if (ret || memcmp(want6, found6, 16)) {
        printf("DNS-GATE follow-up failed errno=%d\n", errno);
        return 6;
    }
    puts("DNS-GATE follow-up AAAA PASS");
    ret = lease ? dns_lookup4("tcp.test", found, 3000)
                : dns_lookup4_at("tcp.test", resolver, found, 3000);
    if (ret || memcmp(want, found, 4)) {
        printf("DNS-GATE TCP fallback failed errno=%d\n", errno);
        return 7;
    }
    puts("DNS-GATE TCP fallback PASS");
    ret=lease?dns_lookup4("retry.test",found,6000)
             :dns_lookup4_at("retry.test",resolver,found,6000);
    if (ret || memcmp(want,found,4)) {
        printf("DNS-GATE lost first query failed errno=%d\n",errno);
        return 8;
    }
    puts("DNS-GATE dropped first UDP query PASS");
    puts("DNS-GATE PASS");
    return 0;
}
