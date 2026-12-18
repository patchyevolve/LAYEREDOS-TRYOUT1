#!/usr/bin/env python3
"""Repeat local IDE boots and validate the native supervisor's persistent log."""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

from mksfs import build_boot_sfs
from test_bios_iso import Guest


WORKERS = 4


def check_boot(out, disk, cpu, expected):
    qemu = shlex.quote(os.environ.get("QEMU", "qemu-system-x86_64"))
    launcher = out / "qemu"
    launcher.write_text(f'#!/bin/sh\nexec {qemu} "$@" -smp {cpu} -cpu qemu64,+rdrand\n')
    launcher.chmod(0o700)
    serial = out / f"boot-{expected // WORKERS}.log"
    with serial.open("wb") as log, Guest(
        log, str(launcher), disk, kernel=Path("build/kernel.elf").resolve(),
        machine="pc", memory=1024 if cpu == 16 else 512,
        stay_on_shutdown=False, accel="tcg,thread=multi",
    ) as guest:
        boot = guest.wait_for(b"SERVICED: finished successfully", 200)
        assert b"[BOOT] Loader: direct/PVH" in boot and b"[SFS] Mounted on 'ata0'" in boot
        assert b"[INIT] Started native PID 1" in boot
        if cpu == 16:
            assert b"[SMP] 15/15 AP(s) online" in boot
        guest.wait_for(b"XINIT: supervisor exited 0; remaining as reaper", 30)
        guest.send(b"echo IDE_LOG_SHELL_READY\r")
        guest.wait_for(b"\r\nIDE_LOG_SHELL_READY\r\n", 35)
        guest.wait_for(b"OS> ", 30)
        guest.send(b"cat /services.log\r")
        result = guest.wait_for(b"OS> ", 50)
        assert result.count(b"WORKER OK\r\n") == expected, result[-2500:]
        guest.send(b"poweroff\r")
        assert b"[POWER] Block cache synced" in guest.wait_for(b"System poweroff.", 90)
        assert guest.process.wait(timeout=25) == 0
    failures = (b"alloc_inode failed", b"create '/services.log' failed", b"exit 125",
                b"KERNEL PANIC", b"PAGE FAULT", b"[POWER] Disk sync failed")
    output = serial.read_bytes()
    assert not any(marker in output for marker in failures), serial
    print(f"PASS IDE {cpu} vCPU, cold boot {expected // WORKERS}: {expected} persisted worker log lines",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cpus", type=int, choices=(1, 16), action="append")
    parser.add_argument("--rounds", type=int, choices=range(1, 6), default=2)
    args = parser.parse_args()
    os.chdir(Path(__file__).resolve().parent.parent)
    cache = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "opertur"
    cache.mkdir(parents=True, exist_ok=True)
    out = Path(tempfile.mkdtemp(prefix="ide-service-log.", dir=cache))
    print(f"IDE serial logs: {out}", flush=True)
    build_env = dict(os.environ, TMPDIR=str(out))
    subprocess.run(["make", "-j2", "build/kernel.elf", "build/init-c.elf",
                    "build/serviced-c.elf", "build/svc-good-c.elf"], env=build_env, check=True)
    build = Path("build")
    files = {f"{name}.elf": (build / f"{name}-c.elf").read_bytes()
             for name in ("init", "serviced", "svc-good")}
    files["init.autostart"] = b"enabled\n"
    files["init.default"] = b"".join(
        f"worker{i} /svc-good.elf - 0 background\n".encode() for i in range(WORKERS)
    )
    template = out / "fixture.sfs"
    build_boot_sfs(build, template, files, total_blocks=8192)
    for cpu in args.cpus or [1, 16]:
        for n in range(1, args.rounds + 1):
            run = out / f"cpu-{cpu}-trial-{n}"
            run.mkdir()
            disk = run / "disk.raw"
            shutil.copyfile(template, disk)
            for boot in (1, 2):
                check_boot(run, disk, cpu, boot * WORKERS)


if __name__ == "__main__":
    main()
