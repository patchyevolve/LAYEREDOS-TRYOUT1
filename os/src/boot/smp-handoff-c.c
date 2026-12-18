/* Benign scheduler regression: ordinary fork, sleep, wait and CPU affinity. */
#include <stdint.h>
#include <stdio.h>
#include <syscall_defs.h>
#include <unistd.h>

static int pin_this_thread(unsigned cpu) {
    uint64_t mask = 1ULL << cpu;
    long result;
    __asm__ volatile("int $0x80" : "=a"(result) :
                     "a"((long)SYS_SCHED_SETAFFINITY), "D"(0L), "S"(&mask) : "memory");
    return (int)result;
}

static unsigned running_cpu(void) {
    unsigned a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
    return b >> 24; /* Test profile: QEMU q35 dense xAPIC IDs 0..15. */
}

static int worker(unsigned index) {
    volatile uint64_t canary[5];
    const struct timespec pause = {0, 2000000};
    for (unsigned round = 0; round < 8; ++round) {
        unsigned cpu = 1 + (index + round * 3) % 15;
        uint64_t seed = (uint64_t)index << 44 | (uint64_t)round << 30 | 0x2030;
        for (unsigned j = 0; j < 5; ++j) canary[j] = seed + j;
        if (pin_this_thread(cpu)) return 1;
        for (int wait = 0; running_cpu() != cpu; ++wait) {
            if (wait == 150 || nanosleep(&pause, NULL)) return 2;
        }
        for (unsigned pass = 0; pass < 3; ++pass) {
            for (volatile unsigned tick = 0; tick < 30000; ++tick) {}
            if (nanosleep(&pause, NULL)) return 3;
            for (unsigned j = 0; j < 5; ++j) if (canary[j] != seed + j) return 4;
        }
    }
    return 0;
}

int main(void) {
    pid_t kids[15];
    unsigned made = 0;
    for (; made < 15; ++made) {
        pid_t pid = fork();
        if (pid < 0) break;
        if (!pid) _exit(worker(made));
        kids[made] = pid;
    }
    int failed = made != 15;
    for (unsigned i = 0; i < made; ++i) {
        int status = -1;
        if (waitpid(kids[i], &status, 0) != kids[i] || status) {
            printf("SMP HANDOFF worker %u exit %d\n", i, status);
            failed = 1;
        }
    }
    puts(failed ? "SMP HANDOFF FAIL" : "SMP HANDOFF PASS: all 15 APs, migration, stack and reaping");
    return failed;
}
