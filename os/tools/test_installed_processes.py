#!/usr/bin/env python3
"""Repeated native process launches from a fresh installed UEFI VM."""
from argparse import ArgumentParser
from pathlib import Path
import shutil
import tempfile

from test_bios_iso import Guest

OVMF = Path("/usr/share/edk2/ovmf")
PROGRAMS = (
    ("hello-c.elf", b"=== ALL TESTS PASSED ==="),
    ("hello-dyn.elf", b"=== hello-dyn ALL TESTS PASSED ==="),
    ("thread_test.elf", b"netns_test: PASS"),
)


def run(iso, logs):
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opertur-process-vm-") as tmp:
        d = Path(tmp)
        disk, variables = d / "disk.raw", d / "vars.fd"
        with disk.open("wb") as f:
            f.truncate(48 * 1024 ** 2)

        def guest(log, media=None):
            shutil.copyfile(OVMF / "OVMF_VARS.fd", variables)
            return Guest(log, "qemu-system-x86_64", disk, media, nvme=True,
                         nvme_serial="opertur-install", memory=256,
                         firmware=(OVMF / "OVMF_CODE.fd", variables), stay_on_shutdown=False)

        with (logs / "install.log").open("wb") as log, guest(log, iso) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 300)

        count = 0
        for boot_no in (1, 2):
            with (logs / f"boot-{boot_no}.log").open("wb") as log, guest(log) as g:
                g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
                g.wait_for(b"OS> ", 60)
                for round_no in range(1, 4):
                    g.shell("run /not-installed.elf", b"not found")
                    for name, expected in PROGRAMS:
                        g.send(f"run /{name}\r".encode())
                        out = g.wait_for(b"OS> ", 90)
                        if expected not in out:
                            raise RuntimeError(out[-1800:])
                        if any(x in out for x in (b": FAIL", b"FAIL:", b"SOME TESTS FAILED", b"PAGE FAULT", b"[PANIC]")):
                            raise RuntimeError(out[-1800:])
                        count += 1
                    print(f"PASS boot {boot_no}, round {round_no}: three native programs and missing-program recovery", flush=True)
                g.send(b"poweroff\r")
                g.wait_for(b"System poweroff.", 30)
                assert g.process.wait(timeout=20) == 0
        print(f"PASS: {count} launches over two disk-only boots", flush=True)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--iso", type=Path, required=True)
    parser.add_argument("--logs", type=Path, required=True)
    args = parser.parse_args()
    run(args.iso.resolve(), args.logs.resolve())
