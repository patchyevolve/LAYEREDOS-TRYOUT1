#include <unistd.h>

int main(void) {
    static const char line[] = "WORKER OK\n";
    /* Submit each test record in one append operation; puts can write its
     * text and newline separately, allowing two workers to interleave. */
    return write(1, line, sizeof line - 1) == sizeof line - 1 ? 0 : 1;
}
