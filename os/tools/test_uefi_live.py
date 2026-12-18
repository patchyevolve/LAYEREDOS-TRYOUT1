#!/usr/bin/env python3
"""Exercise GRUB UEFI live boot in a stock OVMF QEMU guest."""

import argparse
from pathlib import Path
import shutil
import tempfile

from test_bios_iso import Guest, checksum


def test(args, scratch, logs):
    # Only the variable store is writable; the system firmware is opened
    # read-only and the guest never sees a physical host disk.
    variables = scratch / "OVMF_VARS.fd"
    shutil.copyfile(args.ovmf_vars, variables)
    disk = scratch / "untouched.sfs"
    shutil.copyfile(args.rootfs, disk)
    before = checksum(disk)
    with (logs / "uefi-live.log").open("wb") as log, Guest(
            log, args.qemu, disk, args.iso,
            firmware=(args.ovmf_code, variables)) as g:
        menu = g.wait_for(b"The highlighted entry", 45)
        if b"Try OPERtur" not in menu or b"blank UEFI QEMU IDE disk" not in menu or b"BIOS ATA disk" in menu:
            raise RuntimeError("EFI menu must expose Try and UEFI Install, not BIOS Install")
        g.send(b"\r")
        g.wait_for(b"OPERtur GRUB platform: efi")
        g.wait_for(b"[BOOT] Firmware: UEFI (serial live mode)")
        g.wait_for(b"[SFS] Mounted on 'ramdisk'")
        g.wait_for(b"OS> ")
        g.shell("run /hello-c.elf", b"=== ALL TESTS PASSED ===")
        g.shell("run /hello-dyn.elf", b"=== hello-dyn ALL TESTS PASSED ===")
    if checksum(disk) != before:
        raise RuntimeError("EFI live boot changed the attached disk")
    print("PASS: OVMF -> GRUB EFI -> RAM root -> static and dynamic userspace; no disk writes")


def main():
    root = Path(__file__).resolve().parent.parent
    ovmf = Path("/usr/share/edk2/ovmf")
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, default=root / "opertur.iso")
    p.add_argument("--rootfs", type=Path, default=root / "build" / "root.sfs")
    p.add_argument("--ovmf-code", type=Path, default=ovmf / "OVMF_CODE.fd")
    p.add_argument("--ovmf-vars", type=Path, default=ovmf / "OVMF_VARS.fd")
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--logs", type=Path)
    args = p.parse_args()
    with tempfile.TemporaryDirectory(prefix="opertur-uefi-test-") as tmp:
        logs = args.logs or Path(tmp)
        logs.mkdir(parents=True, exist_ok=True)
        try:
            test(args, Path(tmp), logs)
        except (OSError, RuntimeError) as exc:
            p.exit(1, f"FAIL: {exc}; serial log: {logs / 'uefi-live.log'}\n")


if __name__ == "__main__":
    main()
