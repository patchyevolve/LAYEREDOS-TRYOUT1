/* VM-local HTTP test; no Internet dependency. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

int main(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = __builtin_bswap16(8080);
    addr.sin_addr = __builtin_bswap32(0x0a000264U); /* QEMU fixture address */
    if (fd < 0 || connect(fd, (struct sockaddr*)&addr, sizeof addr) != 0) {
        puts("SERVICE-NET FAIL connect");
        return 1;
    }
    const char req[] = "GET /stage8-fixture HTTP/1.0\r\nHost: fixture\r\n\r\n";
    unsigned sent = 0;
    while (sent < sizeof req - 1) {
        int n = send(fd, req + sent, sizeof req - 1 - sent, 0);
        if (n <= 0) { puts("SERVICE-NET FAIL send"); return 1; }
        sent += n;
    }
    const char body[] = "OPERtur service fixture\n";
    char data[256];
    char *split = NULL;
    unsigned received = 0;
    while (received < sizeof(data) - 1) {
        unsigned remaining = sizeof(data) - 1 - received;
        int n = recv(fd, data + received, remaining < 17 ? remaining : 17, 0);
        if (n < 0) { printf("SERVICE-NET FAIL recv after %u bytes\n", received); return 1; }
        if (!n) break;
        received += n;
        data[received] = 0;
        split = strstr(data, "\r\n\r\n");
        /* This HTTP fixture sends a Content-Length-framed response. */
        if (split && received - (unsigned)(split + 4 - data) >= sizeof body - 1) break;
    }
    close(fd);
    data[received] = 0;
    split = strstr(data, "\r\n\r\n");
    char *length = strstr(data, "\r\nContent-Length: 24\r\n");
    if (strncmp(data, "HTTP/1.0 200 ", 13) || !split || !length || length >= split ||
        received - (unsigned)(split + 4 - data) != sizeof body - 1 ||
        memcmp(split + 4, body, sizeof body - 1)) {
        puts("SERVICE-NET FAIL response");
        return 1;
    }
    puts("SERVICE-NET PASS");
    return 0;
}
