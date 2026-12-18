# OPERtur / TRY1

OPERtur is an experimental x86-64 operating system with a freestanding C and assembly kernel. Its reference target is a disposable QEMU guest with 1 GiB of RAM and a blank 2 GiB virtual NVMe disk. Tests that require Secure Boot use OVMF with a temporary test trust store.

The system has a journaled filesystem, native ELF programs, networking, PID 1 and service supervision, and a separate privileged kernel recovery shell. The [architecture map](os/docs/ARCHITECTURE.md) explains how the pieces fit. The [verification record](os/docs/VERIFICATION.md) identifies which build each test actually qualified.

## Build from source

On x86-64 Linux with GNU Make, GCC, GNU binutils, and Python 3, run one configuration at a time from the repository root:

    make -C os -j4 all
    make -C os -j4 BUILD=release all

The debug and release configurations write under `os/build/`. Keep the standard build directory: some embedded ELF link symbols depend on the built file paths.

For an unsigned development ISO with the GRUB image tools and xorriso:

    make -C os -j4 BUILD=release iso

This is not the Secure Boot installer. For signed images, see the [Secure Boot guide](os/docs/UEFI_SECURE_BOOT.md) for signing, VM profiles, and temporary firmware trust. Test only on a disposable guest with a blank virtual disk. Keep signing keys outside the repository. Signing a QEMU test image does not establish stock hardware trust.

- [Architecture and build map](os/docs/ARCHITECTURE.md)
- [Verification and open gates](os/docs/VERIFICATION.md)
- [Source documentation index](os/docs/README.md)
- [Kernel reliability audit](os/docs/KERNEL_RELIABILITY_AUDIT.md)
