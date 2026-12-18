#include <fcntl.h>
#include <unistd.h>

int main(void) {
    int fd = open("/tmp/init-retry-once", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) { close(fd); return 17; }
    return 0;
}
