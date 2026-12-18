#include "syscall_defs.h"

.section .text
.global _start
.type _start, @function
_start:
    movq $SYS_WRITE, %rax
    movq $1, %rdi
    leaq hello_message(%rip), %rsi
    movq $hello_message_size, %rdx
    int $0x80
    movq $SYS_EXIT, %rax
    xorq %rdi, %rdi
    int $0x80
    ud2

.section .rodata
hello_message:
    .ascii "Hello from OPERtur user mode!\n"
.set hello_message_size, . - hello_message
