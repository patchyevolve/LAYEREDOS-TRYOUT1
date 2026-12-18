#ifndef OPERTUR_INIT_POWER_H
#define OPERTUR_INIT_POWER_H

/* SYS_INIT_POWER: only native PID 1 can finish or cancel a request.
 * A root child of PID 1 may observe the pending operation. */
#define OP_POWER_QUERY     0
#define OP_POWER_FINISH    1
#define OP_POWER_CANCEL    2
#define OP_POWER_CONSOLE_OFF    3
#define OP_POWER_CONSOLE_REBOOT 4
#define OP_INIT_BOOT_READY      5
#define OP_POWER_OFF       1
#define OP_POWER_REBOOT    2

#endif
