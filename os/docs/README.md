# OPERtur documentation

Start with the [repository README](../../README.md) for a development boot. For installed images, use a blank disposable disk and choose the appropriate firmware path before building.

| Task | Guide |
| --- | --- |
| Build and find the outputs | [Build guide](Makefile.md) |
| Choose or build installation media | [Image types](ISO_RELEASES.md), [full installed VM](FULL_VM.md), [UEFI Secure Boot](UEFI_SECURE_BOOT.md), [BIOS install](BIOS_INSTALL.md) |
| Run a guest with outbound HTTPS | [Network image](NETWORK_ISO.md) |
| Follow the boot and runtime paths | [Architecture](ARCHITECTURE.md), [kernel invariants](../src/kernel/INVARIANTS.md) |
| Install, publish, or roll back packages | [Package verification](PKG.md), [command packaging](PKG_COMMANDS.md), [package repository](PKG_REPO.md), [package upgrade](PKG_UPGRADE.md) |
| Supervise services and perform OS updates | [Serviced](SERVICED.md), [service acceptance](SERVICE_LAYER_GATE.md), [OS updates](OS_UPDATE.md), [guest update tests](GUEST_OS_UPDATE.md) |
| Check what actually passed | [Verification](VERIFICATION.md), [reliability audit](KERNEL_RELIABILITY_AUDIT.md), [limitations](ACCEPTED_LIMITATIONS.md) |
| Check next work and scope | [Roadmap](ROADMAP.md) |

Use the source as the reference for function signatures, data structures and constants. The guides cover boundaries, operational steps, and behavior that isn't obvious from the implementation.
