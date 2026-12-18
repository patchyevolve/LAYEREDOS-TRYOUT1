# Live CPU information and time

`/proc/cpuinfo` obtains the vendor, brand, advertised instruction features,
and L2 cache (where present) from CPUID on each online CPU. Feature names
describe hardware capability, not whether the kernel has enabled a feature.

`/proc/stat` measures monotonic guest time at real scheduler transitions.
The aggregate and per-CPU rows report combined non-idle time in the system
column and idle time in the idle column, in centiseconds. User and kernel
time are not distinguished yet. Interrupt and context switch counts reflect
delivered hardware IRQs/IPIs and actual scheduler switches. `/proc/uptime`
adds the total idle seconds across online cores. These are not measurements
of time consumed on the Fedora host.

The runtime no longer automatically starts an infinite development ELF
or allocates a dormant test process at every boot. `/hello.elf` is an
explicit, finite userspace smoke test. The UDP timer path paces empty queue
polls while preserving immediate nonblocking reads and bounded deadlines.
When HPET supplies the monotonic clock, userspace sleeps use the same clock
and no longer return early due to a difference from the scheduler's TSC
fallback.

Build the native UEFI image and run
`python3 -B tools/test_stage8_sysfs.py --build NEW_OUTPUT_DIRECTORY` from
`os/`. The gate checks installed read-only proc/sysfs, two timed sleeps on
each tested configuration, real IRQ and switch deltas, native hello
completion, and a busy interval pinned to the last vCPU. A standalone
`--cpu 16` run selects only the 16-vCPU profile. The optional localhost
UDP-forward diagnostic captures only its disposable guest NIC. Both CPU
profiles returned the expected even- and odd-length payloads with valid
checksums on the guest wire. Host-side return delivery through restricted
NAT is not asserted. The separate service-health gate passed on both CPU
profiles after guest sleep was corrected. The legacy 1-GiB/16-vCPU GRUB boot
also required placing allocator metadata in a fully usable RAM extent.

This proves reference VM behavior, not physical CPU hotplug accuracy,
the fallback clock on hardware without HPET, or complete procfs coverage.
