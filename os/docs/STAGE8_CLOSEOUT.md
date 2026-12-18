# Stage 8 closeout checklist

Use the original [roadmap](ROADMAP.md) and [installed VM acceptance gate](SERVICE_LAYER_GATE.md)
together. The checklist below records the work needed to close the stage; it
does not replace or narrow the roadmap requirements.

## Definition of done

- Record each required behavior, a reproducible test, and the evidence for the
  same clean release revision. Independent fixture passes and a successful boot
  are useful development evidence, not release qualification.
- Run debug and release builds, all applicable self-tests, and the shipped entry
  points on a fresh low-CPU and 16-vCPU QEMU Secure Boot reference VM. Include
  1 GiB RAM, 2 GiB NVMe, cold boot, service recovery, orderly shutdown and data
  persistence. Keep existing user VMs out of the test.
- A failure blocks the next stage until root-caused, fixed and covered by a
  regression. Do not quietly downgrade a requirement or turn an unresolved
  issue into a pass. Record real scope limits such as VM-only versus hardware.
- Add work that closes a concrete stability, correctness or usability gap,
  and give it a pass condition. Do not expand scope merely to add features.

## Reference release acceptance

| Area | Evidence required |
| --- | --- |
| IPC and process views | Signed native shared memory, queue deadlines and readiness, descriptor lifetime, event/timer/signal delivery, regular-file readiness, accurate process state, fd views, and memory permissions at 1 and 16 vCPUs. Debug builds additionally run all in-kernel groups. |
| Transport | Four IPv4/IPv6 loopback profiles with and without virtual Ethernet, including nonblocking accept, bidirectional 64 KiB transfers under backpressure, and connection-table saturation. Ethernet profiles check real UDP payloads and checksums and that loopback traffic remains local. HTTPS package tests use restricted local fixture networking. |
| Native init and services | Production PID 1 with event and child-exit readiness, native console handoff and recovery programs with real stdin/stdout/stderr and foreground Ctrl+C, startup ordering, health expiry, dependency recovery, retry exhaustion, process group cleanup, sync and bounded service logs. |
| Events | Direct child event authorization and overrun, filesystem names/content, Ethernet/xHCI virtual edges, controlled allocation refusal, and accepted guest power requests. |
| Package/upgrade integrity | Signed application/dependency and system-path installs, rollback and selected interruptions, trust/replay checks, failed recovery safety and a signed A/B guest update with retained files. |
| Exact installer | A clean revision and hashed native EFI installer. Temporary OVMF trust only, firmware rejects an untrusted signer and tampered media, both fresh 1 GiB/2 GiB reference profiles boot twice from disk, additional whole-disk/near-tail coverage above the minimum, and ordinary guest shutdown never changes Fedora. |

The installed-release report identifies the actual revision, artifact SHA-256
and results. Passing an isolated fixture does not qualify a published ISO.
Hardware battery/AC, physical NICs, stock firmware trust, arbitrary package
lifecycle executables and public IPv6 are outside the VM proof; these must
not be described as verified by the reference matrix.

## Loopback regression gate

`tools/test_stage8_sysfs.py NEW_OUTPUT_DIRECTORY --build --udp-echo` runs
one disposable Secure Boot guest at a time at 1 and 16 vCPUs, with and without
a virtual Ethernet adapter. Each guest exercises three two-process IPv4 and
IPv6 UDP/TCP exchanges, including address-specific binding, an IPv4 alias,
multiple TCP segments and orderly close. A no-response TCP connect must honor a
650 ms monotonic budget; nonblocking connect must return without that wait.
The descriptor gate also checks shared nonblocking flags across dup, fcntl,
and FIONBIO. It verifies `/sys/class/net/lo`;
Ethernet guests must still send correct wire UDP replies, and neither
loopback source nor destination may appear in the capture. The loopback
MTU is 1500 bytes and its bounded queue returns a retry error when full.
These are guest-local transport tests, not public IPv6 qualification.

## Native descriptor gate

`python3 -B tools/test_stage8_ipc.py NEW_OUTPUT_DIRECTORY --build` checks
native IPC at 1 and 16 vCPUs, including the fd and epoll regressions.
An epoll interest is keyed by the numeric descriptor and its open cookie,
not by a bare descriptor number. A closed entry must not wake the waiter
with readiness from an unrelated object reusing that number.
Notified sources use a ready bitmap. Devices without a ready notifier
retain a bounded compatibility path; this isn't universal Linux epoll
parity.
