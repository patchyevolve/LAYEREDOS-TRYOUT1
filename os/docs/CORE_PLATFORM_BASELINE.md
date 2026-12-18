# Core platform baseline before interrupt-routing work

This checkpoint changes documentation only. The source baseline is
`b9812b31d50f40a8414c3dc9c09930c28800c325`.

| Qualified baseline | Evidence |
| --- | --- |
| Installable networking release `1721084` | QEMU q35/UEFI, multithreaded TCG, 1024 MiB RAM, 2048 MiB NVMe, and 16 vCPUs: fresh install, two disk-only boots, all CPUs online and writes persisted. Restricted/local DHCP, DNS, routed IPv6 TCP/UDP and authenticated IPv4 HTTPS passed. DHCP and DNS regressions passed on one and two vCPUs. |
| Native console `b9812b3` | Disposable boot fixtures at one, two and 16 vCPUs passed opt-in, program launch, foreground Ctrl+C, pipe lifetime and return to kernel recovery. This is not a replacement for the published networking ISO. |

The tested profile falls back to legacy PIC when the I/O APIC version
read is zero, and to PIT on TCG where the HPET MMIO probe is intentionally
skipped. A zero version does not establish that KVM is in use. The early
kernel mapping is split into 4 KiB pages to support fine-grained kernel
text and read-only-data protection; the source's TCG explanation has
not been independently reproduced. Recovered NVMe read stalls do not
establish that the underlying stalls are gone.

## Next qualification, in order

1. On disposable q35/TCG VMs, compare the emulator's device registers
   with guest reads. Check the ACPI MADT I/O APIC address, MMIO mapping
   attributes, and the hardware register access sequence before
   changing interrupt routing.
2. Verify that real device interrupts arrive on the intended I/O APIC
   route, honoring ACPI routing overrides. Verify acknowledgement and
   keep the tested PIC fallback when the controller is unavailable.
3. Qualify HPET separately (ACPI discovery, mapped registers, advancing
   counter and fallback). Keep the split mapping until a controlled
   test distinguishes emulator behavior from a guest mapping issue.
4. Recheck serial input and boot/storage/network regressions at one and
   two vCPUs and the 16-vCPU reference profile. Qualify KVM or bare metal
   separately before claiming those profiles work.

Do not replace an installed user VM or a published ISO to run this gate.
The broader service-plane acceptance is separate.

## Verified changes after this checkpoint

- The I/O APIC window is at MMIO base plus 0x10, not plus 0x04. The
  guest comparison read zero from the old address and version 0x20 from
  the correct register. QEMU TCG serial IRQ4 uses the I/O APIC route;
  serial I/O passed in 1-, 2-, and 16-vCPU fixtures. Other peripheral IRQs
  and the accelerated-virtualization and hardware paths were not newly
  qualified. BIOS with ACPI disabled accepted serial commands via the
  PIC fallback; ACPI poweroff in that configuration was not qualified.
- HPET is now a validated ACPI-discovered monotonic source when its
  64-bit counter advances. No HPET comparator replaces the PIT/LAPIC
  timer interrupt routes. The LAPIC calibration is bounded, and timed
  epoll waits use the same HPET clock as timerfd when available.
  Timerfd and epoll passed in 1-, 2-, and 16-vCPU QEMU TCG fixtures
  and on a one-vCPU VM with the HPET device disabled.
- The fault menu uses a checked unmapped read to raise a real kernel
  page fault; QEMU exit-on-reset and reboot-to-prompt were both tested
  in disposable copies. Allocation option 1 remains a bounded check,
  not a system-wide OOM test.
- The valid 4 KiB kernel split and prior delivered image stay unchanged.
  This is a component qualification, not a new exact release or a
  hardware/KVM qualification.
