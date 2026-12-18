#ifndef OPERTUR_BOOT_UPDATE_H
#define OPERTUR_BOOT_UPDATE_H
#include "types.h"
int boot_update_stage(const uint8_t* image, size_t size,
                      uint64_t release, const uint8_t expected_digest[32]);
const uint8_t* boot_update_client(const char* path, size_t* size);
void boot_update_root_ready(void);
int boot_update_confirm(void);
#endif
