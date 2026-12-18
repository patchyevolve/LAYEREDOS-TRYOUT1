#ifndef DIAGNOSTIC_CONSOLE_H
#define DIAGNOSTIC_CONSOLE_H
#include "types.h"
typedef struct boot_fb boot_fb_t;
extern const uint8_t opertur_diag_build;
err_t diag_console_init(const boot_fb_t* fb);
int diag_console_active(void);
void diag_console_put(char c);
void diag_console_stage(unsigned step, const char* description);
void diag_console_fault(unsigned vector, uint64_t rip, uint64_t error, uint64_t address);
void diag_console_panic(const char* reason);
#endif
