#ifndef SERVICE_GROUP_H
#define SERVICE_GROUP_H

/* Service ownership is created with the fork and inherited by descendants.
 * These calls never address unrelated processes by ordinary PID or PGID. */
#define OP_SERVICE_QUERY 0
#define OP_SERVICE_TERM  1
#define OP_SERVICE_FORCE 2

#ifndef TYPES_H
#include <sys/types.h>
pid_t service_fork(void);
/* Returns the member count yet to finish; collects exited adopted children. */
int service_group(pid_t leader, unsigned operation);
#endif

#endif
