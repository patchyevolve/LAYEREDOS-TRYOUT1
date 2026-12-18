#include <fcntl.h>
#include <file_info.h>
#include <unistd.h>
int main(void) {
    const struct timespec delay = {0, 50000000};
    struct vfs_stat st;
    for (int i = 0; i < 60; ++i) {
        if (file_lstat("/tmp/svc-a-ready", &st) == 0 && file_lstat("/tmp/svc-b-ready", &st) == 0) {
            int fd = open("/tmp/serviced.stop", O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd < 0) return 1;
            close(fd);
            return 0;
        }
        nanosleep(&delay, NULL);
    }
    return 2;
}
