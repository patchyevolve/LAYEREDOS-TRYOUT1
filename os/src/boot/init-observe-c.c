#include <child_event.h>
#include <stdio.h>
int main(void) {
    struct child_event event;
    if (system_exit_next(0, &event) >= 0) return 1;
    puts("SYSTEM-EVENT DENIED outside PID 1");
    return 73;
}
