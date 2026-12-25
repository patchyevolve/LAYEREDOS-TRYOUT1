# OPERtur roadmap

For a claim about a particular image or build, use its exact revision in [Verification](VERIFICATION.md). This page is the work queue, not a second test ledger.

## Verified on selected VM profiles

- Boot and install: native UEFI with enrolled test trust, plus separate BIOS and development paths.
- Kernel and userspace: memory allocation, virtual NUMA, SMP, native ELF execution, and a distinct recovery shell.
- Installed system: persistent SFS, signed package install and rollback, A/B OS updates, and service supervision. The complete service-layer result is recorded in [Stage 8 closeout](STAGE8_CLOSEOUT.md).
- Networking: outbound public IPv4 HTTPS on the supported network-enabled test profile.

## Open

- Existing installations need a separate owner-account migration test. The default first-boot owner path, interrupted setup recovery and restricted sudo boundary have passed the exact-image VM smoke on 2026-12-25; package installation through sudo was previously qualified with a disposable signed repository.
- Keep filesystem behavior within its documented limits. In particular, generic atomic cross-directory moves and overwrite are not qualified.
- Qualify public IPv6, stock-firmware trust and physical hardware separately. A two-node QEMU guest is not physical NUMA evidence.

## Parked

Graphics, associated input and timing work, screenshot persistence, and Doom. Do not count a diagnostic text or framebuffer screen as completing graphics.
