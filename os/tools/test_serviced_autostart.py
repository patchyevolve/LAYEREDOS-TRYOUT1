#!/usr/bin/env python3
"""Check the opt-in runner on an installed NVMe guest, not its boot ISO."""
from argparse import ArgumentParser
from pathlib import Path
from test_bios_iso import Guest
import shutil
import tempfile

OVMF = Path("/usr/share/edk2/ovmf")


def run(iso, logs):
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opertur-serviced-") as tmp:
        disk, vars_file = Path(tmp) / "disk.raw", Path(tmp) / "vars.fd"
        with disk.open("wb") as f:
            f.truncate(48 * 1024 ** 2)

        def boot(log, media=None):
            shutil.copyfile(OVMF / "OVMF_VARS.fd", vars_file)
            return Guest(log, "qemu-system-x86_64", disk, media, nvme=True,
                         nvme_serial="opertur-install", memory=256,
                         firmware=(OVMF / "OVMF_CODE.fd", vars_file),
                         stay_on_shutdown=False)

        with (logs / "installer.log").open("wb") as log, boot(log, iso) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 300)

        def command(g, cmd):
            g.send(cmd.encode() + b"\r")
            return g.wait_for(b"OS> ", 90)

        def shutdown(g):
            g.send(b"poweroff\r")
            g.wait_for(b"System poweroff.", 30)
            assert g.process.wait(timeout=20) == 0

        def ready(g):
            g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 90)
            return g.wait_for(b"OS> ", 60)

        with (logs / "boot1.log").open("wb") as log, boot(log) as g:
            assert b"Starting opt-in supervisor" not in ready(g)
            command(g, "cp /stop.conf /services.conf")
            command(g, "touch /services.autostart")
            shutdown(g)

        with (logs / "boot2.log").open("wb") as log, boot(log) as g:
            out = ready(g)
            assert b"Starting opt-in supervisor" in out and b"stopped cleanly" not in out, out[-1600:]
            reply = command(g, "echo RECOVERY-SHELL-STILL-RESPONDS")
            assert reply.count(b"RECOVERY-SHELL-STILL-RESPONDS") >= 2, reply[-1600:]
            if b"stopped cleanly" not in reply:
                g.wait_for(b"SERVICED: stopped cleanly", 90)
            command(g, "cp /cycle.conf /services.conf")
            shutdown(g)

        with (logs / "boot3.log").open("wb") as log, boot(log) as g:
            out = ready(g)
            assert b"Starting opt-in supervisor" in out, out[-1600:]
            if b"invalid configuration" not in out:
                g.wait_for(b"SERVICED: invalid configuration", 60)
            command(g, "rm /services.autostart")
            shutdown(g)

        with (logs / "boot4.log").open("wb") as log, boot(log) as g:
            out = ready(g)
            assert b"Starting opt-in supervisor" not in out, out[-1600:]
            shutdown(g)
    print("PASS opt-in cold-boot activation, working shell, invalid config and opt-out")


if __name__ == "__main__":
    p = ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, required=True)
    p.add_argument("--logs", type=Path, required=True)
    a = p.parse_args()
    run(a.iso.resolve(), a.logs.resolve())
