#!/usr/bin/env python3
"""OVMF integration: guarded install to a blank disk and disk-only persistence."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from mk_uefi_disk import DISK_BYTES
from test_bios_iso import Guest, checksum


def check(args, scratch, logs):
    disk = scratch / "uefi-install.raw"

    def guest(log, iso=None):
        variables = scratch / "OVMF_VARS.fd"
        # Never carry forward a boot entry created during a previous run.
        shutil.copyfile(args.ovmf_vars, variables)
        return Guest(log, args.qemu, disk, iso,
                     firmware=(args.ovmf_code, variables), machine="pc")

    def empty(size=DISK_BYTES):
        with disk.open("wb") as output:
            output.truncate(size)

    def installer(g):
        menu = g.wait_for(b"The highlighted entry", 60)
        if b"blank UEFI QEMU IDE disk" not in menu or b"BIOS ATA disk" in menu:
            raise RuntimeError("unexpected OVMF GRUB install menu")
        g.send(b"i")
        g.wait_for(b"[BOOT] Firmware: UEFI (serial installer mode)", 60)

    empty(DISK_BYTES // 2)
    before = checksum(disk)
    with (logs / "uefi-wrong-size.log").open("wb") as log, guest(log, args.iso) as g:
        installer(g)
        g.wait_for(b"No supported blank-size target or invalid image. Nothing written.")
    if checksum(disk) != before:
        raise RuntimeError("wrong-sized disk changed")

    empty()
    before = checksum(disk)
    with (logs / "uefi-cancel.log").open("wb") as log, guest(log, args.iso) as g:
        installer(g)
        g.wait_for(b"Type exactly INSTALL UEFI ata0 and press Enter:")
        g.send(b"\x1b")
        g.wait_for(b"Cancelled. Nothing written.")
    if checksum(disk) != before:
        raise RuntimeError("cancelled installation changed the disk")

    with disk.open("r+b") as f:
        f.seek(-512, os.SEEK_END)
        f.write(b"DO NOT OVERWRITE")
    before = checksum(disk)
    with (logs / "uefi-refusal.log").open("wb") as log, guest(log, args.iso) as g:
        installer(g)
        g.wait_for(b"Type exactly INSTALL UEFI ata0 and press Enter:")
        g.send(b"INSTALL UEFI ata0\r")
        g.wait_for(b"Refused nonblank disk. Nothing written.", 120)
    if checksum(disk) != before:
        raise RuntimeError("installer changed a nonblank disk")
    print("PASS: wrong capacity, cancellation and nonblank refusal left disks unchanged", flush=True)

    empty()
    with (logs / "uefi-install.log").open("wb") as log, guest(log, args.iso) as g:
        installer(g)
        g.wait_for(b"Type exactly INSTALL UEFI ata0 and press Enter:")
        g.send(b"INSTALL UEFI ata0\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO", 180)
    subprocess.run(["sfdisk", "--verify", str(disk)], check=True)
    print("PASS: UEFI installer wrote and verified the blank QEMU disk; GPT verified independently", flush=True)

    def wait_for_disk_boot(g):
        g.wait_for(b"OPERtur installed GRUB platform: efi", 85)
        g.wait_for(b"[BOOT] Firmware: UEFI (serial disk mode)")
        g.wait_for(b"[SFS] Mounted on 'ata0p2'")
        g.wait_for(b"OS> ")

    with (logs / "uefi-first-boot.log").open("wb") as log, guest(log) as g:
        wait_for_disk_boot(g)
        g.shell("run /hello-c.elf", b"=== ALL TESTS PASSED ===")
        g.shell("run /hello-dyn.elf", b"=== hello-dyn ALL TESTS PASSED ===")
        g.shell("echo UEFI_INSTALL_PERSISTED > /uefi-check", b"uefi-check")
    with (logs / "uefi-reboot.log").open("wb") as log, guest(log) as g:
        wait_for_disk_boot(g)
        g.shell("cat /uefi-check", b"UEFI_INSTALL_PERSISTED")
    print("PASS: OVMF -> disk GRUB EFI -> ATA SFS, both demos, persistence with fresh OVMF vars", flush=True)


def main():
    root = Path(__file__).resolve().parent.parent
    ovmf = Path("/usr/share/edk2/ovmf")
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, default=root / "opertur.iso")
    p.add_argument("--ovmf-code", type=Path, default=ovmf / "OVMF_CODE.fd")
    p.add_argument("--ovmf-vars", type=Path, default=ovmf / "OVMF_VARS.fd")
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--logs", type=Path)
    args = p.parse_args()
    with tempfile.TemporaryDirectory(prefix="opertur-uefi-install-") as tmp:
        logs = args.logs or Path(tmp)
        logs.mkdir(parents=True, exist_ok=True)
        try:
            check(args, Path(tmp), logs)
        except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
            if args.logs is None:
                saved_logs = Path(tempfile.mkdtemp(prefix="opertur-uefi-failure-"))
                for log in logs.glob("*.log"):
                    shutil.copyfile(log, saved_logs / log.name)
                logs = saved_logs
            p.exit(1, f"FAIL: {exc}; serial logs: {logs}\n")


if __name__ == "__main__":
    main()
