#!/usr/bin/env python3
"""Build the BIOS installer ISO and its embedded bootable ATA disk image."""

import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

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


def build(kernel, rootfs, output, install_config):
    rescue = shutil.which("grub2-mkrescue") or shutil.which("grub-mkrescue")
    if not rescue or not shutil.which("xorriso") or not BIOS_MODULES.is_dir():
        raise ValueError("install GRUB BIOS modules, grub-mkrescue and xorriso")
    with tempfile.TemporaryDirectory(prefix="opertur-iso-", dir=output.parent) as temp:
        scratch = Path(temp)
        inner = scratch / "installed"
        outer = scratch / "installer"
        for tree in (inner, outer):
            (tree / "boot" / "grub").mkdir(parents=True)
            shutil.copyfile(kernel, tree / "boot" / "kernel.elf")
        (inner / "boot" / "grub" / "grub.cfg").write_text(INSTALLED_CONFIG)
        shutil.copyfile(install_config, outer / "boot" / "grub" / "grub.cfg")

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
        subprocess.run([rescue, "-d", str(BIOS_MODULES), "-o", str(staged), str(outer)],
                       check=True)
        os.replace(staged, output)
    print(f"BIOS boot/install ISO: {output}")


def main():
    if len(sys.argv) != 5:
        raise SystemExit("usage: mk_bios_iso.py KERNEL_ELF ROOT_SFS OUTPUT_ISO GRUB_CFG")
    try:
        build(*(Path(arg) for arg in sys.argv[1:]))
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f"mk_bios_iso: {exc}") from exc


if __name__ == "__main__":
    main()
