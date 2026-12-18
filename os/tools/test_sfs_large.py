#!/usr/bin/env python3
"""Write a real 64 MiB file on a disposable installed SFS v2 VM."""
from argparse import ArgumentParser
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import shutil
import tempfile

from mk_bios_iso import build
from mksfs import build_boot_sfs
from test_bios_iso import Guest

ROOT = Path(__file__).resolve().parent.parent
MIB = 1024 ** 2
OVMF = Path("/usr/share/edk2/ovmf")


def run(work, iso, logs, small):
    work.mkdir()
    disk, variables = work / "disk.raw", work / "vars.fd"
    with disk.open("wb") as f:
        f.truncate((48 if small else 192) * MIB)
    tag = "full" if small else "large"

    def guest(log, media=None):
        shutil.copyfile(OVMF / "OVMF_VARS.fd", variables)
        return Guest(log, "qemu-system-x86_64", disk, media, nvme=True,
                     nvme_serial="opertur-install", memory=256,
                     firmware=(OVMF / "OVMF_CODE.fd", variables), stay_on_shutdown=False)

    def boot(g):
        g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
        g.wait_for(b"OS> ", 60)

    def available(g):
        g.send(b"df\r")
        df = g.wait_for(b"OS> ", 60)
        hit = re.search(rb"(?m)^nvme0p2\s+(\d+)\s+(\d+)\s+(\d+)", df)
        assert hit, df
        return int(hit[3])

    def execute(g, expected):
        g.send(b"run /sfs-large.elf\r")
        while True:
            g.wait_for(b"SFS-LARGE ", 600)
            msg = g.wait_for(b"\n", 15).strip()
            if msg == expected:
                break
            if not msg.startswith(b"wrote "):
                raise RuntimeError(f"guest result: {msg!r}")
            print(f"{tag}: {msg.decode()}", flush=True)
        g.wait_for(b"OS> ", 30)

    def stop(g):
        g.send(b"poweroff\r")
        g.wait_for(b"System poweroff.", 30)
        assert g.process.wait(timeout=20) == 0

    with (logs / f"{tag}-install.log").open("wb") as log, guest(log, iso) as g:
        g.wait_for(b"The highlighted entry", 90)
        g.send(b"n")
        g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
        g.send(b"INSTALL UEFI nvme0\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO", 300)
    with (logs / f"{tag}-initial.log").open("wb") as log, guest(log) as g:
        boot(g)
        before = available(g)
        if small:
            g.shell("touch /sfs-full", b"")
        execute(g, b"ENOSPC PASS" if small else b"WRITE PASS")
        if not small:
            assert before - available(g) >= 64 * 1024
        stop(g)
    with (logs / f"{tag}-cold.log").open("wb") as log, guest(log) as g:
        boot(g)
        if small:
            g.shell("cat /sfs-guard", b"do not overwrite")
        else:
            execute(g, b"COLD REOPEN TRUNCATE UNLINK PASS")
            # Retain a small tolerance for a directory sector added by the test.
            assert abs(before - available(g)) <= 1
        stop(g)
    print(f"PASS {tag}: fresh install, cold boot and storage checks", flush=True)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--logs", required=True, type=Path)
    parser.add_argument("--only", choices=("large", "full"))
    args = parser.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    kernels = ROOT / "build"
    with tempfile.TemporaryDirectory(prefix="opertur-sfs-large-") as tmp:
        work = Path(tmp)
        iso, sfs = work / "fixture.iso", work / "fixture.sfs"
        build_boot_sfs(kernels, sfs, {"sfs-large.elf": (kernels / "sfs-large-c.elf").read_bytes()})
        build(kernels / "kernel.elf", sfs, iso, ROOT / "boot/grub.cfg",
              uefi_kernel=kernels / "kernel-uefi.elf")
        with ThreadPoolExecutor(2) as pool:
            cases = [pool.submit(run, work / name, iso, args.logs, name == "full")
                     for name in ("large", "full") if args.only in (None, name)]
            for case in cases:
                case.result()
