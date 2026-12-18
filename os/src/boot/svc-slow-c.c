#include <file_info.h>
#include <stdio.h>
#include <unistd.h>
int main(void) {
    const struct timespec delay = {0, 20000000};
    struct vfs_stat st;
    for (int i = 0; i < 100; ++i) {
        if (file_lstat("/tmp/svc-quick-ready", &st) == 0) {
            if (unlink("/tmp/svc-quick-ready")) return 2;
            puts("WORKER SLOW");
            return 0;
        }
        nanosleep(&delay, NULL);
    }
    return 1; /* A serial launcher cannot reach the other worker. */
}
