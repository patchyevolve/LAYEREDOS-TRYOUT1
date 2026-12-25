# OPERtur / TRY1

OPERtur is an experimental x86-64 operating system. It boots its own C and assembly kernel, mounts a journaled filesystem, runs native ELF programs and supervises services from PID 1. The user console and the privileged kernel recovery shell are separate.

## Build and boot

On x86-64 Linux with GNU Make, GCC and GNU binutils:

    make -C os -j4 all
    make -C os run

The second command starts the development kernel in QEMU. This is a quick boot, not an installation or a NUMA test. Build one configuration at a time; release builds use BUILD=release. See the [build guide](os/docs/Makefile.md) for artifacts and the test target.

For a persistent system, follow the [signed UEFI installer guide](os/docs/UEFI_SECURE_BOOT.md) with OVMF and a blank disposable virtual disk. The guide covers test trust enrollment. Never select a host disk. See the [network image guide](os/docs/NETWORK_ISO.md) for the HTTPS profile.

## Where to look

- [Architecture](os/docs/ARCHITECTURE.md): boot, memory, processes, filesystems, networking and services.
- [Verification](os/docs/VERIFICATION.md): exact revisions, what ran and what those runs did not establish.
- [Documentation index](os/docs/README.md): build, installation, packaging and subsystem guides.
- [Roadmap](os/docs/ROADMAP.md): supported VM paths, open work and parked graphics.

The VM results do not establish bare-metal compatibility or trust on stock firmware.
