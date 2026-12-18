# Native service IPC

These are OPERtur's native interfaces. They do not promise binary compatibility with Linux.

| Interface | Behavior and bounds |
| --- | --- |
| `eventfd` | Blocking or nonblocking 64-bit counters. Optional semaphore reads consume one count. Reads and writes wake their peers; readiness supports edge and level triggering. |
| `timerfd` | Blocking or nonblocking relative `CLOCK_MONOTONIC` timers. One-shot and periodic deadlines wake readers and readiness subscribers. Reading returns the accumulated expiration count. No absolute timers or wakeup alarms. |
| `signalfd` | Create a descriptor or update its mask for blocked SIGTERM, SIGCHLD, and SIGUSR1. Blocking and nonblocking reads are available. Records expose the signal number; ordinary signal coalescing applies and SIGCHLD does not replace `waitpid`. |
| System V shared memory | Demand-backed segments up to 64 MiB. Automatic and page-aligned exact-address attachment, without replacing existing mappings. Read-only attachment cannot be changed into writable access. `IPC_STAT`, `IPC_SET`, `IPC_INFO`, `IPC_RMID`, and extended uid/gid/mode controls are available. The original 16-byte `IPC_STAT` structure is unchanged. Limits and counts are available through `IPC_INFO`; attach counts and timestamps are not part of the ABI. Attachment and detachment currently require a single-threaded caller. Forked mappings and surviving views remain valid until their last reference is released. |
| POSIX and anonymous shared memory | Named objects managed by `shm_open`/`shm_unlink` are independent of System V keys. Anonymous `MAP_SHARED` maps the same backing over fork. Per-page protection changes do not discard the shared object. |
| `mq_open` | Up to 16 queues, each up to 128 messages of up to 4096 bytes; default 8 by 256 bytes. Priority 0–31, highest first and FIFO within a priority. Owner-only names use one leading slash, then lowercase letters, digits, hyphens or underscores. Unlink removes the name, not existing opens. Blocking operations wait for a peer; nonblocking operations return EAGAIN. Native relative timeout calls allow up to 60 seconds; no absolute realtime deadlines. One local, one-shot SIGEV_SIGNAL subscriber can receive blocked SIGUSR1 on the next empty-to-nonempty transition without a waiting reader. No SIGEV_THREAD. |
| `epoll` | Level readiness, EPOLLONESHOT (rearm with MOD), and EPOLL_CLOEXEC. Pipes, eventfd, timerfd, Unix, IPv4/IPv6 UDP and TCP sockets, and synchronous regular files support EPOLLET. Signal, queue, and service journal descriptors publish level readiness. Unsupported edge registrations report an error, rather than silently falling back. |
| `poll` | Checks actual socket/VFS readiness with access-mode masking, honors the timeout, and ignores negative descriptors. Invalid nonnegative descriptors report POLLNVAL. The native list holds up to 64 descriptors. |

Readiness registrations keep their original descriptor cookies. Reusing a numeric fd cannot report I/O from an unrelated object. Each epoll instance has 64 stable slots and a ready bitmap; driven sources do not rescan idle registrations. Devices with no notification provider retain the bounded compatibility scan. The registry does not keep a closed socket or pipe alive. Duplication clears `FD_CLOEXEC` except for a no-op `dup2(fd,fd)`.

### Process and system events

Ordinary processes can subscribe to future fork and exit events for direct children. Root PID 1 may additionally observe filesystem changes, virtual Ethernet links, virtual xHCI root-port attach/detach, allocation refusals, and accepted orderly guest power requests. `/init.events` enables tracing process exits; `/init.activity` enables tracing the separate filesystem/device journal. A missed cursor produces an overrun marker, and reading a record does not reap a process. A rejected allocation is not evidence that an OOM killer ran. The guest power event is not a physical battery or AC event.

### Reproduce the native IPC gate

From `os/`, pick an unused output directory. The runner uses disposable Secure Boot QEMU guests, not an existing VM:

```sh
python3 -B tools/test_stage8_ipc.py --build --power-pressure --min-memory 960 NEW_OUTPUT_DIRECTORY
```

The profile runs at 1 and 16 vCPUs with 1 GiB of guest RAM. Network loopback, wire checks, exact fresh installs, package transactions, and physical hardware are separate qualifications.
