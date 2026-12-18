#!/usr/bin/env python3
"""Opt-in PID 1 and retained recovery shell on an installed guest."""
from argparse import ArgumentParser
from pathlib import Path
import re
import shutil
import tempfile

from test_bios_iso import Guest

OVMF = Path("/usr/share/edk2/ovmf")

def run(iso, logs):
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opertur-init-") as td:
        disk, variables = Path(td)/"disk.raw", Path(td)/"vars.fd"
        with disk.open("wb") as f:
            f.truncate(64 * 1024**2)

        def boot(log, media=None):
            shutil.copyfile(OVMF/"OVMF_VARS.fd", variables)
            return Guest(log, "qemu-system-x86_64", disk, media, nvme=True,
                         nvme_serial="opertur-install", memory=512, stay_on_shutdown=False,
                         firmware=(OVMF/"OVMF_CODE.fd", variables))

        def command(g, cmd):
            g.send(cmd.encode() + b"\r")
            return g.wait_for(b"OS> ", 35)

        def poweroff(g):
            g.send(b"poweroff\r")
            g.wait_for(b"System poweroff.", 30)
            assert g.process.wait(timeout=20) == 0

        def orphan(g):
            g.send(b"run /init-orphan.elf\r")
            prefix = g.wait_for(b"INIT: reaped adopted child ", 25)
            pid = re.search(rb"ORPHAN: child ([0-9]+)", prefix)
            assert pid is not None, prefix
            suffix = pid.group(1) + b" exit 37"
            middle = g.wait_for(suffix, 10)
            assert not middle, middle
            # PID 1 and the console use the same serial stream. Let the
            # orphan's audit line finish before checking version output.
            audit = b"INIT: observed process " + suffix
            if audit not in prefix:
                g.wait_for(audit, 10)
            assert b"Layered x86-64 Kernel" in command(g, "version")

        with (logs/"install.log").open("wb") as log, boot(log, iso) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 300)

        with (logs/"setup.log").open("wb") as log, boot(log) as g:
            out = g.wait_for(b"OS> ", 90)
            assert b"INIT: ready as PID 1" not in out
            command(g, "cp /init-fixture.conf /etc/init.conf")
            command(g, "writefile /init.autostart enabled")
            command(g, "writefile /init.events enabled")
            poweroff(g)

        with (logs/"native.log").open("wb") as log, boot(log) as g:
            g.wait_for(b"INIT: ready as PID 1", 90)
            out = g.wait_for(b"SERVICED: retry exit 0", 60)
            for marker in (b"starting setup", b"starting worker",
                           b"retry exit 17", b"starting retry attempt 2"):
                assert marker in out, out
            g.send(b"run /init-observe.elf\r")
            out = g.wait_for(b"INIT: observed process ", 20) + b"INIT: observed process "
            # Other exits can arrive first. Accumulate until the audited
            # shell-owned process reports the unique fixture status.
            while not re.search(rb"SYSTEM-EVENT DENIED outside PID 1.*?INIT: observed process [0-9]+ exit 73", out, re.S):
                out += g.wait_for(b"\r\n", 20) + b"\r\n"
                if len(out) > 12000:
                    raise AssertionError(out)
            orphan(g)
            assert b"SERVICE ENV PASS" in command(g, "cat /services.log")
            g.send(b"kill 1\r")
            g.wait_for(b"INIT: requested cooperative service shutdown", 30)
            g.wait_for(b"SERVICED: stopped cleanly", 30)
            g.wait_for(b"INIT: supervisor exited 0; remaining as reaper", 25)
            orphan(g)
            command(g, "cp /init-invalid.conf /etc/init.conf")
            poweroff(g)

        with (logs/"invalid.log").open("wb") as log, boot(log) as g:
            g.wait_for(b"INIT: ready as PID 1", 90)
            out = g.wait_for(b"INIT: supervisor exited 1; remaining as reaper", 40)
            assert b"invalid configuration" in out and b"starting a" not in out, out
            orphan(g)
            command(g, "rm /init.autostart")
            poweroff(g)

        with (logs/"optout.log").open("wb") as log, boot(log) as g:
            assert b"INIT: ready as PID 1" not in g.wait_for(b"OS> ", 90)
            assert b"OPERtur" in command(g, "version")
            poweroff(g)
    print("PASS opt-in PID 1, service order/retry, SIGTERM, orphan reaping, PID 1 events and rescue shell")

if __name__ == "__main__":
    p = ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, required=True)
    p.add_argument("--logs", type=Path, required=True)
    a = p.parse_args()
    run(a.iso.resolve(), a.logs.resolve())
