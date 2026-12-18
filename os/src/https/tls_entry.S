.section .text
.globl _tls_entry
.type _tls_entry,@function
_tls_entry:
    push %rdi
    push %rsi
    push %rdx
    sub $8, %rsp
    lea __ehdr_start(%rip), %rdi
    call tls_self_relocate
    add $8, %rsp
    pop %rdx
    pop %rsi
    pop %rdi
    test %eax, %eax
    jnz 1f
    jmp _start
1:
    mov $127, %edi
    xor %eax, %eax
    int $0x80
    ud2
.section .note.GNU-stack,"",@progbits
