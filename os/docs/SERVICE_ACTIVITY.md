# Service activity feed

Root native PID 1 can open `service_event_open(OP_EVENT_ACTIVITY,
OP_EVENT_SYSTEM)` and read fixed-size `struct service_event` records.
This is a nonblocking descriptor. Use epoll for readiness, or read until
`EAGAIN`. A trusted `/init.activity` marker enables a bounded console trace
in the shipped init. It does not enable init itself; `/init.autostart` is
still required. The marker is independent of `/init.events` (process exits).
Ordinary children cannot open an activity descriptor or use an inherited
system reader.

- **Filesystem names:** successful VFS create, mkdir, remove, rename,
  hard link and symlink operations. Fields are operation, actor PID
  (zero for kernel context), source fingerprint and destination fingerprint.
  A missing path is zero. For create/remove/mkdir the affected path is the
  source, and for symlink only the new link path is reported. Paths are FNV-1a
  64-bit hashes of the exact input bytes, not normalized paths or secure
  identities. A record is not a grant of access or a disk-durability receipt.
  This is not a content-write feed, per-directory watch, or replay service.
- **Device link:** reported when the e1000-family primary Ethernet link
  changes. Fields are device ID, up (0 or 1) and the sampled status register.
  The first sample establishes a baseline. Edges shorter than the polling
  interval can coalesce. This is not general PCI/USB hot-plug support.

Subscriptions see records from their open time. Activity and process
events occupy separate bounded journals and must be opened on separate
descriptors. Each reader has its own cursor. A type of zero indicates an
overrun; the first field gives the number of journal slots skipped. Treat
that record as a request to inspect current state, not proof that nothing
changed.

Test with `bash tools/run_service_activity_gate.sh NEW_OUT_DIR`. The gate
uses fresh local NVMe fixtures and restricted QEMU networking. It checks
activity isolation, failed creation silence, independent epoll readers, gap
reporting, denial outside PID 1, and both Ethernet link edges toggled through
QMP. A second fixture verifies the shipped opt-in init trace.
