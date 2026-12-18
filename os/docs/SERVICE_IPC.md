# Native service IPC subsets

- `eventfd`: nonblocking 64-bit counter. Optional semaphore reads consume
  one count at a time. Registers for read/write readiness via epoll.
- `timerfd`: nonblocking relative CLOCK_MONOTONIC one-shot and interval
  timers. Reading returns the number of pending expirations. Registers
  for read readiness via epoll. No absolute timers or wakeup alarms.
- `signalfd`: nonblocking, create-only descriptor for blocked SIGTERM and
  SIGCHLD and SIGUSR1. Reads report the signal number, and do not replace `waitpid`.
- `shmget`/`shmat`: native System V subset with numeric keys (or IPC_PRIVATE),
  single-threaded automatic-address attachment, read-only attachment,
  `shmdt`, and IPC_STAT/IPC_RMID. An attachment remains valid after removal;
  a later lookup of the same key can create an independent segment. Segment
  size is limited to 1 MiB. No fixed-address attach, IPC_SET, timestamps, or
  attach-count fields. Named POSIX shared mappings are independent of these IDs.
- `mq_open`: named priority queues, up to 16 queues of up to
  16 messages and 256 bytes per message. Higher priority is delivered first;
  equal priority remains FIFO. Names have one leading slash and lowercase
  letters, digits, hyphens and underscores thereafter. The name can be
  unlinked without invalidating already-open descriptors. The configured
  message size bounds receive buffers. Other users cannot open an owner's
  queue unless privileged. This is not a full POSIX message queue API:
  blocking and nonblocking operations, per-open flags and queue attributes,
  and native relative timeouts up to 60 seconds are available. Timed calls
  use a relative millisecond API, not POSIX absolute realtime deadlines.
  A queue supports one one-shot local SIGEV_SIGNAL subscriber using blocked
  SIGUSR1, on the next empty-to-nonempty transition when no receiver is
  waiting. Notification can be cancelled; SIGEV_THREAD is not supported.
  Normal final-thread exit drops the process's VFS references and queue
  subscriptions. This is not a forced-termination or pipe EOF guarantee.

Disposable installed-VM runners: `tools/run_eventfd_gate.sh`,
`tools/run_timerfd_gate.sh`, `tools/run_signalfd_gate.sh`,
`tools/run_sysv_shm_gate.sh`, and `tools/run_mqueue_gate.sh`. Pass a scratch
output directory to each with bash.

### PID 1 process-exit events

The native init process can read the same per-boot ring using
`system_exit_next`, including exits owned by the kernel recovery shell.
Ordinary processes cannot use this view; their existing `child_event_next`
view remains parent-scoped. Both views retain up to 64 events total and
report a cursor gap on overrun. Events do not substitute for reaping.
The legacy cursor interfaces remain available.

`service_event_open(mask, flags)` opens a new nonblocking typed event
descriptor, readable through `read` and observable in epoll. Ordinary
processes can subscribe to future direct-child fork and exit events. PID 1
running as root may request a system-wide view, which can also select
allocator-pressure events (not a report that a particular process was killed).
Subscriptions start at the current tail of the 64-record journal and have
independent cursors. A zero-type record reports a reader overrun. Child-only
readers are not given a count of unrelated missed events. The descriptor
does not grant a forked child access to its creator's stream, and reading it
does not reap processes. Init uses the descriptor when /init.events is present.

The installed gate checks process-exit/fork delivery, masks and scoping,
epoll, overflow, and native init observation. Hardware and filesystem changes
are not exposed, and allocator pressure isn't forced by the test.
