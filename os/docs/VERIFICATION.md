# Verification and open gates

## Reproduce a basic check

Run make -C os test-all for the debug kernel suite; inspect the reported test groups and failures. For an installed-image claim, start with a new disk, record the source revision, image hash, firmware/test-trust setup and accelerator, then verify a native program and a persistent file after booting from disk without the installer. The [build guide](Makefile.md) and [image guide](ISO_RELEASES.md) distinguish the entry points.

A compile, a kernel self-test, a guest smoke run and qualification of an exact release image are separate kinds of evidence.

| Revision | Verified scope | Limitation |
| --- | --- | --- |
| `8f8cdcc912c0bc517171b1de10619bdf59c255d9`, v0.2.0-rc.10 | Historical QEMU/OVMF Secure Boot install and 1/16-vCPU acceptance for persistence, signed package failure cases, OTA, rollback and service supervision. Signed ISO SHA-256 `6b42571d5e643a4821bed5961bc88bf1c1e095aea01aacc12ba035d7f549342e`. See [Stage 8 closeout](STAGE8_CLOSEOUT.md). | Exact historical image, not a newer release. |
| `a5162cb8ce36be2707f662a5a1b4bddba2c5b535` | Disposable signed two-node TCG and KVM tests, including distances, writable contiguous placement and fallback. Separate five-minute mixed SMP fixture passed on 4 and 16 vCPUs. | Emulated topology and a bounded workload, not physical NUMA or all subsequent revisions. |
| `2d2a64da5e550d3c2042d1653822c610c9ea7873` | 104 kernel tests; signed 4/16-vCPU regular-file alias, fork/exec, close-on-exec and pipe checks; BIOS and UEFI release builds. Prior focused fixes are recorded in [the kernel audit](KERNEL_RELIABILITY_AUDIT.md). | No new signed installer or fresh full Stage 8 release qualification claimed. |
| `d8055b7a9a15e0fb7c6191ef4b06adbda5de4aac`, comment cleanup | All 104 debug checks passed across six suites. Independently, QEMU TCG/q35 with OVMF test trust passed signed install to a blank 2 GiB NVMe disk, four vCPUs across two NUMA nodes, two disk-only cold boots, dynamic ELF on the admin user console, separate recovery, public IPv4 HTTPS, persistent file and clean guest shutdown. Signed ISO SHA-256: `56ee494e748a052e8a1e4634babf6502dd473a5753088cf1279ed08b332fe2da`. | Follows the public baseline; not the owner/sudo candidate, a fresh Stage 8 qualification, or a hardware test. |
| `e5d934497f095206d6532bec1c7ae0b7cb76be5c`, combined owner candidate | QEMU TCG, four vCPUs and two NUMA nodes: fresh Secure Boot install; interruption at passphrase confirmation and successful restart; normal owner login, ELF and public HTTPS; authenticated signed package install and persistent app/home file after a disk-only cold boot. | Disposable pinned test repository; not a public package service or a full Stage 8 rerun. |
| `032401b5da5e73893fe2c03765f9031eeb5f11e0`, 2026-12-25 | Exact signed ISO SHA-256 `b85d2e43e13b5a45fd55fc76ba8b1c1dcbb875a784e092f8dd4f8c05fbf26759`; fresh QEMU TCG/q35 install to a blank 2 GiB NVMe with 1 GiB RAM, four vCPUs/two virtual NUMA nodes. Interrupted setup recovery, UID 1000 login, dynamic ELF, public IPv4 HTTPS (109,913 bytes, matching host SHA-256), restricted sudo refusal, locked logout and persistent home file after cold boot passed. Launcher tests 3/3. | Manual installer has no enrolled package repository; not a fresh full Stage 8 run or hardware qualification. |

Open: physical hardware and stock-firmware trust, real multi-node NUMA, public IPv6, ordinary-user daily workflow, generic atomic SFS overwrite and cross-directory moves, wider stream descriptor semantics, and durability outside the reviewed test conditions. Shared-address-space SMP mapping changes remain outside the qualified profiles. A newer binary release needs its own exact revision, image hash and acceptance record.

## December 25 consolidated TRY1 qualification

The production source at `31644c3104eb77c797bbeff50dc6730a01284bad` was retained in `7443157b4f74c4a77faa378fe1f4015bba32b7dd`; the latter changes test readiness and the opt-in private OTA fixture only.

- Debug and BIOS/UEFI release builds; 106 kernel checks each at 1 and 16 vCPUs.
- Signed installation, firmware refusal of untrusted/tampered images, disk-only cold boots and persistent files, including 2 GiB and 4 GiB virtual disks.
- First-boot owner setup, interrupted confirmation recovery, UID 1000 login, native dynamic ELF, two virtual NUMA nodes, public IPv4 HTTPS, package-only authenticated sudo, and persistent home files and installed apps. The signed owner test ISO at 7443157 had SHA-256 `9671dacb07aba80b2e7fd560e6762811bad5c3380e6f4edd9eda921b9b1d3941`; it contained a disposable signed package fixture, not a public repository.
- Managed services, default-console recovery, log rotation, IPC peer identity and shared-memory stress, proc/fd, sysfs networking, content events, USB hotplug, package visibility and repository workflows passed on 7443157.
- Signed package dependencies, upgrades, rollback, removal and injected power cuts passed across the qualification and focused retests. OTA A/B at 1 and 16 vCPUs on 7443157 rejected invalid updates and stale mutable authority, preserved data across interrupted staging, confirmed valid trial boot, refused replay and rolled back an unconfirmed trial.
- One USB-only keyboard run using QMP auto-release missed Enter. A separate explicit key-down/key-up test completed three different repeated-key commands on each of three fresh USB-only boots (two 1-vCPU, one 16-vCPU), across ring wraps, without retries or serial fallback. The initial missed event's exact cause was not established.

These are disposable QEMU/OVMF test-trust results, not stock-firmware or physical-hardware certification. Graphics, broader hardware support and general-purpose sudo remain outside the qualified scope. The public source snapshot may have a different commit identity; its production tree must match the qualified source, and its newly built image requires its own smoke test.


## First-boot input fix and recorded user walkthrough

The focused signed-image test on December 25 used source
`8c765b3537721bee9e93d47bf146a78526a3fd9d`. The published snapshot
[`aca1094`](https://github.com/patchyevolve/LAYEREDOS-TRYOUT1/tree/aca1094a2aa0240a3c359c564e00d958fb68f3e6)
has the identical tracked tree (`3968255605d474fddff7e568e74d6ecd8a9a4095`).
The signed recording ISO SHA-256 is
`8eeaeb62fa61f844bbe7d9de22659e2229918774d5f1206a01f945f6c7f47f80`.
The test used QEMU TCG/q35, OVMF test trust, four vCPUs, 1 GiB RAM over two
virtual NUMA nodes and a fresh 2 GiB virtual NVMe disk. No package fixture was
installed.

All nine focused checks passed: signed installation, recovery after
interrupted passphrase confirmation, handling blank input and EOF at first
boot (including ignored Ctrl+C and invalid username), owner login, two-node
SRAT/SLIT, dynamic ELF as UID 1000, public IPv4 HTTPS, locked logout and a
disk-only reboot with a persistent home file. The HTTPS SHA-256 was
`e4f426bac6206b67fdf9e0da826154f70588db2133a0a86b15cde4ff725d8937`.

On December 26, the manual walkthrough of the matching signed installer
showed installation, first-boot owner setup, non-root login, native dynamic
ELF execution, file creation, a second boot with the same file present and
an HTTPS download of 109,913 bytes to the home directory. Exit returned to
the login prompt. This is a focused smoke test and a recorded user workflow,
not a fresh full Stage 8 qualification or bare-metal test.
