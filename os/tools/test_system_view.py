#!/usr/bin/env python3
"""Repeated native process launches from a fresh installed UEFI VM."""
from argparse import ArgumentParser
from pathlib import Path
import shutil
import tempfile

from test_bios_iso import Guest

OVMF = Path("/usr/share/edk2/ovmf")


def run(iso, logs):
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opertur-process-vm-") as tmp:
        d = Path(tmp)
        disk, variables = d / "disk.raw", d / "vars.fd"
        with disk.open("wb") as f:
            f.truncate(48 * 1024 ** 2)

        stub = d / "qemu-with-nic"
        stub.write_text('#!/bin/sh\nexec qemu-system-x86_64 "$@" -netdev user,id=local,restrict=on -device e1000,netdev=local,mac=52:54:00:12:34:56\n')
        stub.chmod(0o700)
        def guest(log, media=None, qemu="qemu-system-x86_64"):
            shutil.copyfile(OVMF / "OVMF_VARS.fd", variables)
            return Guest(log, qemu, disk, media, nvme=True,
                         nvme_serial="opertur-install", memory=256,
                         firmware=(OVMF / "OVMF_CODE.fd", variables), stay_on_shutdown=False)

        with (logs / "install.log").open("wb") as log, guest(log, iso) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 300)

        for boot_no, have_nic in enumerate((False, True), 1):
            qemu = str(stub) if have_nic else "qemu-system-x86_64"
            with (logs / f"boot-{boot_no}.log").open("wb") as log, guest(log, qemu=qemu) as g:
                g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
                g.wait_for(b"OS> ", 60)
                if have_nic:
                    g.send(b"ls /sys/class/net\r")
                    assert b"eth0" in g.wait_for(b"OS> ", 30)
                g.send(b"run /system-view.elf " + (b"nic" if have_nic else b"no-nic") + b"\r")
                out = g.wait_for(b"OS> ", 90)
                assert b"SYSTEM-VIEW PASS" in out, out[-1600:]
                g.send(b"poweroff\r")
                g.wait_for(b"System poweroff.", 30)
                assert g.process.wait(timeout=20) == 0
                print(f"PASS memory totals and network views (NIC present={have_nic})", flush=True)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--iso", type=Path, required=True)
    parser.add_argument("--logs", type=Path, required=True)
    args = parser.parse_args()
    run(args.iso.resolve(), args.logs.resolve())
