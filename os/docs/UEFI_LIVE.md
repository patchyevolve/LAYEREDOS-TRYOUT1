# UEFI boot and virtual-disk installation

`make -C os iso` builds `os/opertur.iso` with GRUB for both BIOS and x86_64 UEFI.
In UEFI mode choose **Try OPERtur** for a RAM-only session (no disk writes), or
**Install OPERtur** for one of the QEMU-only disk installers. The kernel uses an EFI framebuffer when one is available, and also mirrors
output to COM1 serial at 115200 baud.

## Install to IDE in QEMU

Use QEMU's `pc` (i440fx) machine with x86_64 OVMF, Secure Boot off, and a
**new, zero-filled 64 MiB IDE disk** at primary master (`ata0`). Do not attach
a host block device. At the serial prompt enter `INSTALL UEFI ata0` exactly.
Escape cancels. The installer requires the standard QEMU ATA model, checks
the exact disk capacity, scans every sector for nonzero data, and verifies
each write. Once it reports success, power off, remove the ISO, and boot
the same virtual disk.

The installed disk has a protective MBR and a GPT (primary and backup),
a FAT32 EFI System Partition with `EFI/BOOT/BOOTX64.EFI`, and a separate
writable SFS root partition. The firmware can discover the fallback EFI
loader even with a fresh OVMF variables file. GRUB loads the kernel from
its embedded image, so no other disk or saved EFI boot entry is needed.

For the separate QEMU NVMe installer and NVMe disk boot, see
[NVMe installation and boot](NVME_BOOT.md).

This is not a physical-hardware installer. SATA/AHCI, Secure Boot,
dual boot, resizing, and recovery after power loss are out of scope.
[BIOS installation](BIOS_INSTALL.md) still uses its separate BIOS payload.

## Build and verify

Use GRUB BIOS and x86_64 EFI modules, grub-mkrescue, grub-mkstandalone,
xorriso, dosfstools, mtools, sfdisk, QEMU and non-Secure-Boot OVMF. The tests
create their own disposable disks and writable firmware variable stores.

```sh
make -C os iso
python3 -B os/tools/test_uefi_install.py --logs /tmp/opertur-uefi-test
python3 -B os/tools/test_uefi_live.py --logs /tmp/opertur-uefi-live
python3 -B os/tools/test_bios_iso.py --logs /tmp/opertur-bios-test
```

The install test checks refusal on the wrong disk size and on nonblank
data at the end of the disk, Escape cancellation, GPT verification, disk-only
boot, static and dynamic userspace, and file persistence across a cold
boot with fresh OVMF variables. Override `--ovmf-code` and `--ovmf-vars` if
your firmware files live elsewhere. `make -C os iso-bios` still builds a
separate legacy-only ISO without the EFI tools.

## Visible console on installed UEFI systems

UEFI live boot, the VM installer and the installed boot menu now use a
framebuffer when firmware supplies a supported mode. The shell accepts both
the local keyboard and COM1. If the framebuffer is unavailable, COM1 still
works. The BIOS build still uses its legacy text console.

For an existing **offline, raw OPERtur VM disk**, create an upgraded copy
without reinstalling or writing to the source:

```sh
python3 -B os/tools/refresh_uefi_esp.py OLD.raw os/opertur.iso NEW.raw
```

The tool replaces only the UEFI boot file in the copy and verifies that all
bytes outside the EFI partition are unchanged. Keep the original as a rollback
and point the powered-off VM at the copy. Do not use this on a physical disk
or with a VM in a saved memory state.

See [Variable VM sizing](VM_SIZING.md) for the supported disk range, RAM
requirements and how the installer sizes the GPT and SFS root.
