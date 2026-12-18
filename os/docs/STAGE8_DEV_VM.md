# Stage 8 development VM

For current bring-up, use QEMU TCG, UEFI (OVMF), 512 MiB RAM, one virtual
CPU, and a sparse raw NVMe test disk. The 256 MiB disk in the profile gate is
a test allocation, not a storage recommendation for apps. Use a fresh disk
and the documented `opertur-install` installer serial. Never aim the installer
at an existing working disk.

Earlier two-vCPU threaded builds could give up on a still-pending NVMe
completion, while one vCPU and single-threaded TCG passed. With the updated
TCG polling path, both one and two vCPUs passed two installed disk-only
boots using QEMU 11.1.3 with default threading. A separate disposable
fixture also passed on each profile: three processes write 128 KiB each,
then verify every byte before and after a cold boot. Normal hardware does
not use the emulator's extra observation budget. KVM, physical controllers,
larger SMP configurations and different QEMU versions were not verified.

The profile checks native programs, the static service lifecycle, package
utility startup and cold-boot file persistence. Other subsystems have their
own gates. The optional one-vCPU extended check also enables native init,
checks its one-shot service and log, confirms invalid config leaves the
recovery shell usable, and verifies removing the enable marker works.

To build a new local development ISO, use a fresh source snapshot and
`bash tools/build_stage8_dev.sh OUT_DIR SOURCE_COMMIT` from its os directory.
Supply the commit used for that snapshot. The ISO includes the service runner,
native init and the package utility, but no test ELF fixtures; the default recovery shell
remains in charge. A build marker inside the image and its external SHA-256
file distinguish it from a released ISO. The kernel still reports its baseline
version. The build script never overwrites an existing image of the same name.

Run `python3 -B tools/test_stage8_profile.py --iso ISO --logs OUT --cpus 1`
for the reference check. Add `--native-init` for the extended init check.
To run the two-vCPU workaround in a separate folder,
use `--cpus 2 --tcg-single`. These scripts create and discard their own disks.

For the focused byte-for-byte storage test, run
`bash tools/run_nvme_integrity_gate.sh OUT 2` (or `OUT 1` for the control).
It installs to a new VM disk, not the user's existing VM or host disk.
