#ifndef PERCPU_H
#define PERCPU_H

#include "types.h"
#include "smp.h"

/* Access fields in the current or a selected CPU's SMP record.









 */

#define this_cpu_ptr(field)  (&smp_this_cpu()->field)
#define per_cpu_ptr(cpu, field) (&smp_get_per_cpu(cpu)->field)

/* Shorthand for common per-CPU fields */
#define this_cpu_current()   ((void*)smp_this_cpu()->cpu_thread)
#define this_cpu_id()        (smp_this_cpu()->cpu_id)

#endif /* PERCPU_H */
