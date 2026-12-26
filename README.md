# OPERtur / TRY1

OPERtur is an experimental x86-64 operating system written in C and assembly. It boots its own kernel, mounts persistent storage, runs native ELF programs and supervises services from PID 1. It is being developed and tested as a complete system, from boot to an ordinary user session.

## Implemented subsystems

- Platform and kernel: interrupt and timer handling, physical and virtual memory, SMP, virtual NUMA, scheduling, processes and IPC.
- Storage: NVMe, VFS and SFS with journaled metadata updates and persistent files.
- Networking: Ethernet, ARP, IPv4/IPv6, UDP/TCP, DHCP, DNS and authenticated TLS through the native HTTPS client.
- Userspace: static and dynamic ELF execution, shell commands, owner accounts and separate restricted recovery.
- Service layer: native PID 1, supervised services, health checks and bounded logs; signed packages, dependency management, rollback and staged A/B system updates.

These capabilities have been exercised in selected QEMU profiles. The [verification record](os/docs/VERIFICATION.md) identifies the exact revisions and scope of each test, including the December 25 consolidated kernel and service-layer qualification.

## Build and boot

On x86-64 Linux with GNU Make, GCC, GNU binutils and QEMU:

```sh
make -C os -j4 all
make -C os run
```

This is a development boot, not a persistent installation or NUMA test. Build one configuration at a time; release builds use `BUILD=release`. See the [build guide](os/docs/Makefile.md) for artifacts, dependencies and the test target.

## Install and run as a user

Follow the [full installed-VM guide](os/docs/FULL_VM.md) for the reproducible walkthrough: prepare a blank 2 GiB virtual NVMe disk, install using the signed UEFI path, boot from the disk and create an owner account. It uses QEMU TCG and a private OVMF test-trust store. Never select a host disk.

In the installed guest, sign in and try:

```text
id
pwd
touch demo.txt
ls
run /hello-dyn.elf
run /https-get.elf --output rfc9112.txt www.rfc-editor.org /rfc/rfc9112.txt
```

Run each command individually. In the recorded walkthrough, the owner ran as UID 1000, the native dynamic ELF checks passed, the home file survived a second boot, and the HTTPS client saved a 109,913-byte document from the RFC Editor. See the [network image guide](os/docs/NETWORK_ISO.md) and [signed UEFI guide](os/docs/UEFI_SECURE_BOOT.md) for prerequisites and limits.

## Documentation

- [Architecture](os/docs/ARCHITECTURE.md): boot, memory, processes, filesystems, networking and services.
- [Verification](os/docs/VERIFICATION.md): exact revisions, test evidence and open gates.
- [Documentation index](os/docs/README.md): build, installation, packaging and subsystem guides.
- [Roadmap](os/docs/ROADMAP.md): supported VM paths, open work and parked graphics.

OPERtur is experimental. The current VM results do not establish bare-metal compatibility, public IPv6 operation or trust on stock firmware. Graphics and broader hardware support remain open. The repository provides source and instructions, not a published installer download.
