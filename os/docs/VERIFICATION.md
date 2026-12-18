# Verification and open gates

A compile, a kernel self-test, a guest smoke run and qualification of an exact release image are separate kinds of evidence.

| Revision | Verified scope | Limitation |
| --- | --- | --- |
| `8f8cdcc912c0bc517171b1de10619bdf59c255d9`, v0.2.0-rc.10 | Historical QEMU/OVMF Secure Boot install and 1/16-vCPU acceptance for persistence, signed package failure cases, OTA, rollback and service supervision. Signed ISO SHA-256 `6b42571d5e643a4821bed5961bc88bf1c1e095aea01aacc12ba035d7f549342e`. See [Stage 8 closeout](STAGE8_CLOSEOUT.md). | Exact historical image, not a newer release. |
| `a5162cb8ce36be2707f662a5a1b4bddba2c5b535` | Disposable signed two-node TCG and KVM tests, including distances, writable contiguous placement and fallback. Separate five-minute mixed SMP fixture passed on 4 and 16 vCPUs. | Emulated topology and a bounded workload, not physical NUMA or all subsequent revisions. |
| `2d2a64da5e550d3c2042d1653822c610c9ea7873` | 104 kernel tests; signed 4/16-vCPU regular-file alias, fork/exec, close-on-exec and pipe checks; BIOS and UEFI release builds. Prior focused fixes are recorded in [the kernel audit](KERNEL_RELIABILITY_AUDIT.md). | No new signed installer or fresh full Stage 8 release qualification claimed. |

Open: physical hardware and stock-firmware trust, real multi-node NUMA, public IPv6, ordinary-user daily workflow, generic atomic SFS overwrite and cross-directory moves, wider stream descriptor semantics, and durability outside the reviewed test conditions. Shared-address-space SMP mapping changes remain outside the qualified profiles. A newer binary release needs its own exact revision, image hash and acceptance record.
