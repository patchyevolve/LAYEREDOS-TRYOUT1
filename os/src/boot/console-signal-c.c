#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static volatile int interrupted;
static void on_int(int sig) { if (sig == SIGINT) interrupted = 1; }
int main(void) {
    if (signal(SIGINT, on_int) == SIG_ERR || kill(getpid(), SIGINT) || !interrupted) return 1;
    interrupted = 0;
    puts("FOREGROUND TEST READY");
    const struct timespec interval = {0, 20000000};
    for (int i = 0; i < 1200 && !interrupted; ++i) nanosleep(&interval, NULL);
    if (!interrupted) return 2;
    puts("FOREGROUND CHILD HANDLED SIGINT");
    return 0;
}
