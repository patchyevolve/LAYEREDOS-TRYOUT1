#include <stdio.h>
#include <unistd.h>
#include <sys/socket.h>

int main(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = __builtin_bswap16(18081);
    if (listener < 0 || bind(listener, (struct sockaddr*)&addr, sizeof addr) ||
        listen(listener, 4)) return 1;
    puts("TCP-CLOSE READY");
    for (int i = 0; i < 24; ++i) {
        int fd = accept(listener, NULL, NULL);
        char data;
        if (fd < 0 || recv(fd, &data, 1, 0) != 1 || (unsigned char)data != i ||
            send(fd, &data, 1, 0) != 1 || recv(fd, &data, 1, 0) != 0 || close(fd)) {
            printf("TCP-CLOSE FAIL %d\n", i);
            return 2;
        }
        printf("TCP-CLOSE ROUND %d\n", i);
    }
    if (close(listener)) return 3;
    puts("TCP-CLOSE PASS");
    return 0;
}
