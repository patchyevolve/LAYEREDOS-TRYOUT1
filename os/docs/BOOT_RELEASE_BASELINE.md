# Boot release checkpoint before Stage 8 services

Source: `c14aa862d5b110c85cded1f47a731bb0e3406390`.
Exact ISO SHA-256:
`35cce8f893d43e8cf83e24800ae593937eb54b07daa9af8aea60b65bc3e2f512`.

- QEMU q35 UEFI NVMe, multithreaded TCG: 1/2 vCPUs with 512 MiB RAM
  and 256 MiB disk; 16 vCPUs with 1024 MiB RAM and a 2048 MiB disk.
- Each profile passed fresh install, two disk-only cold boots, static and
  dynamic ELF execution, persisted writes, and local DHCP/DNS, SLAAC,
  routed IPv6 TCP/UDP, and authenticated HTTPS.
- Replayed router announcements did not interrupt the partially typed
  shell command. Direct prebuilt-kernel launch passed both panic reset
  policies, exit and reboot to a working prompt.
- The first 16-vCPU installer run stopped on an uncertain NVMe write;
  the identical ISO passed on a new blank disk. The timeout is not fixed.
- This is not Stage 8 acceptance, a hardware/KVM qualification, or a
  guarantee for public networking. Keep existing user VM disks untouched.

Stage 8 implementation starts with bounded shutdown and exact ownership
of workers in the existing supervisor. Preserve the recovery console and
test separately from the boot release.
