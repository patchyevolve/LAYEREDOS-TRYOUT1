#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

int main(void) {
    struct sockaddr_in6 peer = {0}, reply = {0};
    const unsigned char target[16] = {0x20, 1, 0x0d, 0xb8, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x99};
    const char payload[] = "ipv6-routed-udp";
    char data[32];
    socklen_t reply_size = sizeof(reply);
    peer.sin6_family = AF_INET6;
    peer.sin6_port = __builtin_bswap16(17280);
    memcpy(peer.sin6_addr, target, sizeof(target));
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    struct timeval limit = {.tv_sec = 4, .tv_usec = 0};
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit))) return 1;
    if (sendto(fd, payload, sizeof(payload), 0, (struct sockaddr*)&peer, sizeof(peer)) != sizeof(payload)) {
        puts("IPV6-ROUTE send failed");
        return 2;
    }
    ssize_t n = recvfrom(fd, data, sizeof(data), 0, (struct sockaddr*)&reply, &reply_size);
    close(fd);
    if (n != sizeof(payload) || memcmp(data, payload, sizeof(payload)) ||
        reply.sin6_family != AF_INET6 || reply.sin6_port != peer.sin6_port ||
        memcmp(reply.sin6_addr, target, sizeof(target))) {
        puts("IPV6-ROUTE receive failed");
        return 3;
    }
    int stream = socket(AF_INET6, SOCK_STREAM, 0);
    const char message[] = "ipv6-routed-tcp";
    memset(data, 0, sizeof(data));
    if (stream < 0 || setsockopt(stream, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) ||
        connect(stream, (struct sockaddr*)&peer, sizeof(peer))) {
        puts("IPV6-ROUTE TCP connect failed");
        return 4;
    }
    if (send(stream, message, sizeof(message), 0) != (ssize_t)sizeof(message)) return 5;
    size_t done = 0;
    while (done < sizeof(message)) {
        ssize_t n = recv(stream, data + done, sizeof(message) - done, 0);
        if (n <= 0) { puts("IPV6-ROUTE TCP receive failed"); return 6; }
        done += (size_t)n;
    }
    close(stream);
    if (memcmp(data, message, sizeof(message))) return 7;
    puts("IPV6-ROUTE TCP PASS");
    puts("IPV6-ROUTE PASS");
    return 0;
}
