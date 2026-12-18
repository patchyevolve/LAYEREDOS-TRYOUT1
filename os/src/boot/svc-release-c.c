#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
int main(void) {
    int fd = open("/tmp/svc-quick-ready", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return 1;
    close(fd);
    puts("WORKER OK");
    return 0;
}
