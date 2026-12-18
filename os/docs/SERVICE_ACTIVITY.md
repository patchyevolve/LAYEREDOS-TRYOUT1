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
  This is separate from content events, not a per-directory watch.
- **Filesystem content:** successful nonempty regular-file writes and real
  length changes from truncate on SFS or tmpfs. Fields are operation, actor
  PID, open-time path fingerprint and bytes written or final length. Duplicate
  and inherited descriptors retain the original open spelling. No contents
  are exposed; the event does not imply that storage was synced.
- **Device link:** reported when the e1000-family primary Ethernet link
  changes. Fields are device ID, up (0 or 1) and the sampled status register.
  The first sample establishes a baseline. Edges shorter than the polling
  interval can coalesce.
- **USB root-port presence:** distinct attach and detach records report the
  device type, controller BDF, one-based xHCI port and reported speed ID.
  Firmware must assign the controller's MMIO BAR. The observer can enable
  PCI memory decoding, but never enables DMA, resets the controller or
  configures a device. Already connected devices establish the initial
  baseline. Changes shorter than the 100 ms polling interval can coalesce.
  This does not enumerate devices behind hubs or provide a working USB
  input/storage driver, nor does it support PCI-controller moves.

Allocation pressure is a separate system process event. Its fields identify
the allocation requester (zero from kernel context), pages requested and
free pages when reported. A failed allocation is not itself a process kill. Heap compaction is deferred
to a worker so a failed heap allocation does not recursively take the heap lock.

An accepted native guest power request publishes its mode (power off or
reboot) and requester PID (zero for kernel context). Requests that fail
authorization do not publish a record. PID 1 receives both this event and
allocator refusals without requiring optional trace markers. This is a
guest lifecycle event; it does not represent host power state, battery
status, or a physical AC plug/unplug. The bounded `fault pressure` fixture
makes an impossible guest request without consuming memory.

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

For root-port changes, build the native UEFI image and the Stage 8 native
init programs, then run `python3 -B tools/test_stage8_usb_presence.py NEW_OUT_DIR`.
The test hot-plugs virtual tablets on a private QMP socket, verifies the
production init activity stream, and checks guest shutdown. It uses
disposable firmware and NVMe images and does not test physical hardware.
