#include <unistd.h>
#include <stdio.h>

int main(void) {
    int child = fork();
    if (child < 0) return 1;
    if (child) {
        printf("ORPHAN: child %d\n", child);
        return 0;
    }
    const struct timespec delay = {0, 50000000};
    for (int i = 0; i < 40; ++i) {
        if (getppid() == 1) _exit(37);
        nanosleep(&delay, NULL);
    }
    return 2;
}
