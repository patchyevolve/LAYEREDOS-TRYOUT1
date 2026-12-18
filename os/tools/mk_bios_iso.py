#!/usr/bin/env python3
"""Build a BIOS/UEFI ISO and its firmware-specific ATA disk payloads."""

import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

from mk_uefi_disk import build_uefi_disk

INSTALLED_CONFIG = """serial --unit=0 --speed=115200
terminal_input console serial
terminal_output console serial
set gfxpayload=text
set default=0
set timeout=2

menuentry "Boot installed OPERtur" {
    multiboot2 /boot/kernel.elf
    boot
}
"""
BIOS_MODULES = Path("/usr/lib/grub/i386-pc")
EFI_MODULES = Path("/usr/lib/grub/x86_64-efi")


def build(kernel, rootfs, output, install_config, bios_only=False, uefi_kernel=None, release_info=None):
    rescue = shutil.which("grub2-mkrescue") or shutil.which("grub-mkrescue")
    if not rescue or not shutil.which("xorriso") or not BIOS_MODULES.is_dir():
        raise ValueError("install GRUB BIOS modules, grub-mkrescue and xorriso")
    if not bios_only and not (EFI_MODULES / "multiboot2.mod").is_file():
        raise ValueError("install GRUB x86_64 EFI modules or use make iso-bios")
    with tempfile.TemporaryDirectory(prefix="opertur-iso-", dir=output.parent) as temp:
        scratch = Path(temp)
        inner = scratch / "installed"
        outer = scratch / "installer"
        for tree in (inner, outer):
            (tree / "boot" / "grub").mkdir(parents=True)
            shutil.copyfile(kernel, tree / "boot" / "kernel.elf")
        if not bios_only:
            if uefi_kernel is None:
                raise ValueError("dual-firmware ISO needs --uefi-kernel")
            shutil.copyfile(uefi_kernel, outer / "boot" / "kernel-uefi.elf")
        (inner / "boot" / "grub" / "grub.cfg").write_text(INSTALLED_CONFIG)
        shutil.copyfile(install_config, outer / "boot" / "grub" / "grub.cfg")

        if release_info is not None:
            shutil.copyfile(release_info, outer / "OPERTUR-RELEASE.json")
        disk = outer / "boot" / "install.img"
        subprocess.run(
            [rescue, "-d", str(BIOS_MODULES), "-o", str(disk), str(inner),
             "--", "-append_partition", "2", "0x7f", str(rootfs.resolve())],
            check=True,
        )
        # Validate the layout the in-guest installer and SFS discovery expect.
        with disk.open("rb") as f:
            mbr = f.read(512)
            if (len(mbr) != 512 or mbr[510:] != b"\x55\xaa"
                    or mbr[446] != 0x80 or mbr[450] != 0xcd or mbr[466] != 0x7f):
                raise ValueError("xorriso did not create the expected BIOS hybrid MBR")
            start, count = struct.unpack_from("<II", mbr, 470)
            if not start or (start + count) * 512 > disk.stat().st_size:
                raise ValueError("invalid SFS partition bounds")
            f.seek(start * 512)
            source = rootfs.read_bytes()
            if count * 512 != len(source) or f.read(len(source)) != source:
                raise ValueError("the appended SFS partition does not match root.sfs")
        if disk.stat().st_size > 64 * 1024 * 1024:
            raise ValueError("disk image exceeds the current BIOS installer limit")

        staged = scratch / "opertur.iso"
        if not bios_only:
            build_uefi_disk(uefi_kernel, rootfs, outer / "boot" / "install-uefi.img", EFI_MODULES)
        platform_args = ["-d", str(BIOS_MODULES)] if bios_only else []
        subprocess.run([rescue, *platform_args, "-o", str(staged), str(outer)], check=True)
        os.replace(staged, output)
    label = "BIOS boot/install" if bios_only else "BIOS and UEFI boot/install"
    print(f"{label} ISO: {output}")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for arg in ("kernel", "rootfs", "output", "install_config"):
        p.add_argument(arg, type=Path)
    mode = p.add_mutually_exclusive_group(required=True)
    mode.add_argument("--bios-only", action="store_true")
    mode.add_argument("--uefi-kernel", type=Path)
    p.add_argument("--release-info", type=Path)
    a = p.parse_args()
    try:
        build(a.kernel, a.rootfs, a.output, a.install_config, a.bios_only, a.uefi_kernel, a.release_info)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f"mk_bios_iso: {exc}") from exc


if __name__ == "__main__":
    main()
