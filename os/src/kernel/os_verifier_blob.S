#include "opertur_os_verifier.h"

#if OPERTUR_OS_VERIFIER_ENABLED
.section .rodata,"a",@progbits
.balign 16
.global opertur_os_verifier_begin, opertur_os_verifier_end
opertur_os_verifier_begin:
.incbin OPERTUR_OS_VERIFIER_IMAGE
opertur_os_verifier_end:
#endif
.section .note.GNU-stack,"",@progbits
