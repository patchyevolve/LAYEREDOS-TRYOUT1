# Multicore and storage stability

The previous Stage 8 development image used single-threaded TCG at 16
guest CPUs. The ordinary installed service startup fixture exited QEMU
before a stop request on two historical kernels with multithreaded TCG.
The same fixture passed with single-threaded TCG.

## Scheduler

Previously a running thread could become stealable before its outgoing
kernel stack pointer was saved. A separate window let a scheduler call
retain per-CPU pointers across a timer interrupt and a migration.
Scheduler entry now masks local interrupts before reading CPU-local
state. Run-queue selection claims the thread under the queue lock, and
the assembly switch clears outgoing ownership only after saving RSP and
moving to the incoming stack. A queued early wake is harmless while the
previous context still owns that stack.

The BSP now prepares each secondary CPU's idle stack before SIPI so AP
startup does not depend on completing an expensive allocator scan on
the temporary stack. APs enable interrupts on the dedicated stack,
never during the trampoline-to-idle handoff. The regression tests a
normal 15-worker fork, migration, stack integrity and wait across all
15 application CPUs in addition to service startup and shutdown.

## Filesystems and block cache

Previously a miss made a disk-cache slot visible before the device had
filled it. A racing lookup could read old bytes, and failed reads could
leave a poisoned cache entry. Reads now fill a private buffer and only
publish complete bytes under the cache lock. Concurrent writes take
precedence. Failed panic writeback retains dirty data and is reported
as incomplete, not as flushed. Directory lookup releases temporary
unmatched entries; SFS enumeration works from a local inode snapshot.

## NVMe wait

Before this change, diagnostic TCG samples included a stale completion
after only 128 queue polls but over 40 seconds by the guest TSC. A
separate 128 MiB one-vCPU write-through install stopped on a write
with the controller still ready and the old CQ identity present.

Slow TCG waits now consult the validated HPET clock at intervals,
allow one additional observation window after a large forward jump,
and keep a bounded fallback. A ready controller alone is not evidence
of a completed write. Only a matching completion is accepted. Existing
bounded read recovery remains; an uncertain write is never reissued
and blocks further I/O on that controller instance.

The formerly failing write-through installer completed after this
change, with commands observed after their former TSC deadline. This
verifies that timing path, not that every kind of NVMe timeout or
hardware persistence failure is eliminated.
