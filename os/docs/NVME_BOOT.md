# UEFI boot from a virtual NVMe disk

OPERtur can use the NVMe controller that QEMU emulates on a `q35` machine.
The verified configuration is x86_64 OVMF without Secure Boot, one controller
and namespace 1 with 512-byte logical sectors and no metadata.

Build the dual-firmware ISO, then run the disk-only regression:

```sh
make -C os iso
python3 -B os/tools/test_nvme_boot.py --logs /tmp/opertur-nvme-test
```

The test extracts the existing UEFI installer payload from the ISO to a new
temporary raw file, then attaches that file as the VM's only disk, as NVMe.
The VM never receives the ISO, a direct kernel, or a host block device. Fresh
OVMF variables are used for each boot. The kernel checks the GPT header and
entry-array checksums before mounting `nvme0p2`. The test reads a known file,
runs the static and dynamic ELF demos, writes a marker, and reads that marker
back after a cold restart. A short emulated queue exercises ring wraparound.

The driver maps the PCI memory BAR (including its upper half), resets any
firmware-owned queues, and uses polled admin and I/O rings with one outstanding
command. Data moves through a dedicated aligned DMA page. The driver splits
long requests into page-sized pieces and uses Force Unit Access on writes.
It stops submitting commands if a completion times out or does not match.

## Install to a blank virtual NVMe disk

Use a QEMU `q35` guest with TCG (not KVM), non-Secure-Boot OVMF, and a fresh
zero-filled 64 MiB raw file. Present that file as the guest's only disk, on
one QEMU NVMe controller with serial `opertur-install` and one active
namespace (NSID 1, 512-byte logical sectors, no metadata). Never pass a host
block device. Choose **Install OPERtur (blank 64 MiB UEFI QEMU NVMe disk)**
in the ISO GRUB menu, then type `INSTALL UEFI nvme0` on the serial console.
Escape cancels.

The installer refuses other NVMe controllers or active namespaces, additional
registered disks, the wrong capacity or serial, and any nonzero sector.
It scans the entire disk before writing and checks the data after each write.
After success, power off and remove the ISO. Boot from the same NVMe disk.

The end-to-end test starts with an empty file, performs installation over
the serial console, checks the result against the exact ISO payload, and
cold-boots twice with fresh OVMF variables and no ISO. It also verifies that
the disks are unchanged in the refusal and cancellation cases.

```sh
make -C os iso
python3 -B os/tools/test_nvme_install.py --logs /tmp/opertur-nvme-install-test
```

The UEFI IDE installer remains separate. For an installed UEFI boot attach
exactly one OPERtur root disk (IDE or NVMe); the kernel refuses to choose
if both have valid roots. Physical hardware, 4 KiB logical sectors, multiple
namespaces and Secure Boot remain outside this milestone.

See also [UEFI boot and virtual-disk installation](UEFI_LIVE.md).
