# Building OPERtur

Run GNU Make from the repository root with -C os, or from the os directory without it. Use GCC and GNU binutils on x86-64 Linux. ISO creation also needs the image tools for the selected firmware path. See [image types](ISO_RELEASES.md) before treating an ISO as an installer.

| Command from the repository root | Result |
| --- | --- |
| make -C os all | Compiles the debug kernel and its embedded userspace. |
| make -C os BUILD=release all | Compiles the release kernel. |
| make -C os run | Rebuilds and starts the development kernel in QEMU; it is not disk installation. |
| make -C os BUILD=release iso | Builds the ordinary GRUB development ISO, not signed install media. |
| make -C os test-all | Builds the debug test kernel and runs its kernel self-tests in QEMU. Inspect group results, not just the shell exit status. |

Debug and release products are kept under os/build/. Keep the normal layout; some embedded ELF link symbols depend on their object paths. Run one configuration at a time. Release asset builders and the temporary test trust setup are described in the [Secure Boot guide](UEFI_SECURE_BOOT.md).

Read the [architecture map](ARCHITECTURE.md) to trace the kernel and shipped programs. Use [Verification](VERIFICATION.md) to distinguish a successful compile from a guest run.
