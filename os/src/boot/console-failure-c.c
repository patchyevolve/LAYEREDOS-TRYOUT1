/* Disposable replacement session service: fail after taking the TTY. */
#include <stdio.h>
#include <unistd.h>

extern int console_claim(void);

int main(void) {
    if (getppid() != 1 || setpgid(0, 0) || console_claim()) return 1;
    puts("CONSOLE FAILURE FIXTURE CLAIMED");
    char line[16];
    if (read(0, line, sizeof line) < 1) return 2;
    _exit(42);
}
