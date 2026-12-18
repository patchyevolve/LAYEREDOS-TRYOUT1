# BIOS boot and installation

OPERtur uses GRUB with the Multiboot2 handoff. In BIOS mode the ISO has
two entries. For the separate UEFI path, see [UEFI boot and installation](UEFI_LIVE.md).

* **Try OPERtur (RAM only, no disk writes)** is the default. It boots the
  bundled programs from RAM and does not mount an attached disk.
* **Install OPERtur (blank BIOS ATA disk)** opens a text installer on the
  VGA/PS/2 console or COM1 serial (115200 baud). After showing the target and image sizes,
  it requires the exact phrase `INSTALL ata0` (Escape cancels). It verifies
  the entire target is zeroed before writing, verifies every chunk, and
  writes the MBR last. A failed write can leave a partially populated target.

This is a BIOS/legacy-boot installer for the first emulated IDE/ATA disk
(`ata0`). The disk must be blank, large enough for the image, and at most
64 MiB in this first version. Use a disposable 32 MiB QEMU disk. It does
not resize the filesystem, install alongside an existing OS, support
AHCI/NVMe targets, or provide UEFI/Secure Boot or physical hardware support.
Do not point the test at a host disk.

## Build and exercise

From the TRY1 repository root, with GCC/binutils, GRUB BIOS tools and modules,
Python and xorriso installed:

```sh
make -C os -j4 iso
python3 -B os/tools/test_bios_iso.py
```

The ISO is `os/opertur.iso`. The regression creates its own disks and verifies
live boot with no writes, cancellation, refusal of a nonblank target, installation
and reboot with the ISO removed. For manual VM use:

```sh
disk=$(mktemp --suffix=.raw)
truncate -s 32M "$disk"
printf 'Disposable VM disk: %s\n' "$disk"
qemu-system-x86_64 -machine pc -m 512 -nic none -boot d \
  -cdrom os/opertur.iso -drive file="$disk",format=raw,if=ide \
  -serial stdio
```

After the installer says it finished, power off the guest. Boot again without
`-cdrom` and with `-boot c`. The installed disk contains a read-only GRUB boot
partition and a writable SFS partition (reported as `ata0p2`). Direct QEMU
`-kernel` boot remains available separately for development.
