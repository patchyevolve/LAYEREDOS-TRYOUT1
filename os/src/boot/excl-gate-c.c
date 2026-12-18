#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static int writer(void) {
    int fd = open("/exclusive.keep", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return errno == EEXIST ? 3 : 4;
    int n = write(fd, "K", 1);
    close(fd);
    return n == 1 ? 0 : 5;
}

static int test(void) {
    int prior = open("/exclusive.keep", O_RDONLY);
    if (prior >= 0) {
        close(prior);
    } else {
        int pid = fork();
        if (pid < 0) return 1;
        if (!pid) _exit(writer());
        int parent = writer(), child = -1;
        if (waitpid(pid, &child, 0) != pid ||
            !((parent == 0 && child == 3) || (parent == 3 && child == 0)))
            return 2;
    }
    if (open("/exclusive.keep", O_WRONLY | O_CREAT | O_EXCL | O_TRUNC, 0600) >= 0 ||
        errno != EEXIST) return 3;
    int fd = open("/exclusive.keep", O_RDONLY);
    char data[2];
    if (fd < 0 || read(fd, data, sizeof data) != 1 || data[0] != 'K') return 4;
    close(fd);
    return 0;
}

int main(void) {
    int ret = test();
    if (ret) printf("EXCL-GATE FAIL %d\n", ret);
    else puts("EXCL-GATE PASS");
    return ret;
}
