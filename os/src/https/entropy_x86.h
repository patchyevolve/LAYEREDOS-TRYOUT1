#ifndef OPERTUR_TLS_ENTROPY_X86_H
#define OPERTUR_TLS_ENTROPY_X86_H
#include <stddef.h>
#include <stdint.h>

/* Deliberately independent of the OS's legacy timing-based generator.
 * This is a platform contract: CPU hardware or its trusted hypervisor
 * must provide RDRAND. A missing or exhausted source never yields bytes.
 * Nothing here claims that entropy is trustworthy on an untrusted hypervisor. */
static inline int opertur_tls_entropy(uint8_t *out, size_t size) {
    if (!size) return 0;
    if (!out) return -1;
#if defined(__x86_64__) && !defined(OPERTUR_TEST_NO_HARDWARE_ENTROPY)
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(1U), "c"(0U));
    if (ecx & (1U << 30)) {
        size_t done = 0;
        while (done < size) {
            unsigned char ok = 0;
            uint64_t value = 0;
            for (unsigned attempt = 0; attempt < 10; ++attempt) {
                __asm__ volatile("rdrand %0; setc %1" : "=&r"(value), "=qm"(ok) : : "cc");
                if (ok) break;
                __asm__ volatile("pause");
            }
            if (!ok) break;
            for (unsigned i = 0; i < 8 && done < size; ++i, ++done) {
                out[done] = (uint8_t)value;
                value >>= 8;
            }
        }
        if (done == size) return 0;
    }
#endif
    for (size_t i = 0; i < size; ++i) ((volatile uint8_t *)out)[i] = 0;
    return -1;
}

#endif
