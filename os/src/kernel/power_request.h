#ifndef KERNEL_INIT_POWER_H
#define KERNEL_INIT_POWER_H
#include "types.h"

void init_power_enable(void);
err_t init_power_request(unsigned mode);
int init_power_control(unsigned command);

#endif
