#!/usr/bin/env python3
"""Boot a disposable v1 install after replacing just its EFI image."""
from argparse import ArgumentParser
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

from refresh_uefi_esp import upgrade
from test_bios_iso import Guest

OVMF = Path("/usr/share/edk2/ovmf")


def run(old, new, logs):
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opertur-v1-compat-") as d:
        d = Path(d)
        disk, changed, variables = d / "v1.raw", d / "updated.raw", d / "vars.fd"
        with disk.open("wb") as f:
            f.truncate(48 * 1024 ** 2)

        def guest(log, image, media=None):
            shutil.copyfile(OVMF / "OVMF_VARS.fd", variables)
            return Guest(log, "qemu-system-x86_64", image, media, nvme=True,
                         nvme_serial="opertur-install", memory=192,
                         firmware=(OVMF / "OVMF_CODE.fd", variables), stay_on_shutdown=False)

        def boot(g):
            g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
            g.wait_for(b"OS> ", 60)

        def stop(g):
            g.send(b"poweroff\r")
            g.wait_for(b"System poweroff.", 30)
            assert g.process.wait(timeout=20) == 0

        with (logs / "compat-install.log").open("wb") as log, guest(log, disk, old) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 300)
        with (logs / "compat-old.log").open("wb") as log, guest(log, disk) as g:
            boot(g)
            g.shell("writefile /v1-note V1_DATA_RETAINED", b"writefile: ok")
            stop(g)

        upgrade(disk, new, changed)
        for phase in (1, 2):
            with (logs / f"compat-new-{phase}.log").open("wb") as log, guest(log, changed) as g:
                boot(g)
                g.shell("cat /v1-note", b"V1_DATA_RETAINED")
                if phase == 1:
                    g.shell("writefile /v1-after V1_FORMAT_STILL_WRITABLE", b"writefile: ok")
                g.shell("cat /v1-after", b"V1_FORMAT_STILL_WRITABLE")
                stop(g)

        root = json.loads(subprocess.check_output(["sfdisk", "--json", str(changed)]))
        root = root["partitiontable"]["partitions"][1]["start"]
        with changed.open("rb") as f:
            f.seek(root * 512)
            assert struct.unpack("<I", f.read(4))[0] == 0x53465301
    print("PASS v1: preexisting bytes kept, cold-boot writes work, on-disk format unchanged")


if __name__ == "__main__":
    cli = ArgumentParser(description=__doc__)
    cli.add_argument("--old-iso", type=Path, required=True)
    cli.add_argument("--new-iso", type=Path, required=True)
    cli.add_argument("--logs", type=Path, required=True)
    a = cli.parse_args()
    run(a.old_iso.resolve(), a.new_iso.resolve(), a.logs.resolve())
