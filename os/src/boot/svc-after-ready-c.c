#include <fcntl.h>
#include <file_info.h>
#include <unistd.h>
int main(void) {
    struct vfs_stat st;
    if (file_lstat("/tmp/svc-ready-probe", &st)) return 1;
    int fd = open("/tmp/serviced.stop", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return 2;
    close(fd);
    return 0;
}
