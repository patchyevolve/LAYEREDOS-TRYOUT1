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

        with (logs / "boot1.log").open("wb") as log, boot(log) as g:
            g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 90)
            g.wait_for(b"OS> ", 60)
            out = command(g, "run /svc-wait.elf")
            assert b"WAIT-GATE PASS" in out, out
            out = command(g, "run /serviced.elf")
            expected = (b"starting base attempt 1", b"starting dependent attempt 1",
                        b"starting broken attempt 1", b"broken exit 17",
                        b"starting broken attempt 2", b"broken exit 17",
                        b"skipped skipped (dependency failed)", b"finished with failures")
            at = 0
            for marker in expected:
                at = out.find(marker, at)
                assert at >= 0, out
                at += len(marker)
            assert b"starting broken attempt 3" not in out and b"starting skipped" not in out, out
            assert b"WORKER " not in out, out
            data = command(g, "cat /services.log")
            assert data.count(b"WORKER OK") == 2 and data.count(b"WORKER FAILED") == 2, data

            for name in ("cycle", "unknown", "duplicate", "badbg", "badenv", "dupdep", "multicycle"):
                command(g, f"cp /{name}.conf /services.conf")
                out = command(g, "run /serviced.elf")
                assert b"invalid configuration" in out and b"starting " not in out, out

            command(g, "cp /env.conf /services.conf")
            out = command(g, "run /serviced.elf")
            assert b"starting cfg attempt 1" in out and b"finished successfully" in out, out
            assert b"SERVICE ENV PASS" in command(g, "cat /services.log")
            command(g, "cp /join.conf /services.conf")
            out = command(g, "run /serviced.elf")
            assert (0 <= out.find(b"starting base") < out.find(b"starting joined") and
                    0 <= out.find(b"starting cfg") < out.find(b"starting joined") and
                    b"finished successfully" in out), out
            command(g, "cp /badjoin.conf /services.conf")
            out = command(g, "run /serviced.elf")
            assert b"skipped joined (dependency failed)" in out and b"starting joined" not in out, out
            command(g, "cp /clean.conf /services.conf")
            out = command(g, "run /serviced.elf")
            assert b"finished successfully" in out, out
            command(g, "cp /bg.conf /services.conf")
            out = command(g, "run /serviced.elf")
            assert b"starting base attempt 1" in out, out
            markers = [b"starting slow attempt 1", b"starting quick attempt 1",
                       b"quick exit 0", b"slow exit 0"]
            positions = [out.find(m) for m in markers]
            assert min(positions) >= 0 and max(positions[:2]) < min(positions[2:]), out
            assert b"starting retry attempt 2" in out and b"starting retry attempt 3" not in out, out
            assert out.count(b"retry exit 17") == 2 and b"finished with failures" in out, out
            command(g, "cp /stop.conf /services.conf")
            out = command(g, "run /serviced.elf")
            expected = (b"requesting stop for b", b"stop result b exit 0",
                        b"requesting stop for a", b"stop result a exit 0", b"stopped cleanly")
            pos = 0
            for marker in expected:
                pos = out.find(marker, pos)
                assert pos >= 0, out
                pos += len(marker)
            assert b"attempt 2" not in out and b"finished successfully" in out, out
            command(g, "cp /ready.conf /services.conf")
            out = command(g, "run /serviced.elf")
            expected = (b"starting backend", b"ready backend", b"starting client",
                        b"stop result client exit 0", b"stop result backend exit 0", b"stopped cleanly")
            pos = 0
            for marker in expected:
                pos = out.find(marker, pos)
                assert pos >= 0, out
                pos += len(marker)
            assert b"finished successfully" in out, out
            command(g, "cp /notready.conf /services.conf")
            out = command(g, "run /serviced.elf")
            assert b"readiness timed out for backend" in out, out
            assert b"skipped client (dependency unavailable)" in out and b"starting client" not in out, out
            assert b"finished with failures" in out, out
            shutdown(g)
        boot1 = (logs / "boot1.log").read_bytes()
        for bad in (b"[EXIT] WARN", b"PAGE FAULT", b"[PANIC]"):
            assert bad not in boot1, boot1[-6000:]

        with (logs / "boot2.log").open("wb") as log, boot(log) as g:
            g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 90)
            g.wait_for(b"OS> ", 60)
            out = command(g, "cat /services.log")
            assert out.find(b"TERM WORKER B") < out.find(b"TERM WORKER A") and b"TERM WORKER B" in out, out
            assert b"SERVICE ENV PASS" in out, out
            assert out.count(b"WORKER OK") == 5 and out.count(b"WORKER FAILED") == 5 and b"WORKER SLOW" in out, out
            shutdown(g)
    print("PASS dependency order, bounded retries, failed dependency, invalid graphs, readiness/timeout, persistent logs")


if __name__ == "__main__":
    p = ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, required=True)
    p.add_argument("--logs", type=Path, required=True)
    a = p.parse_args()
    run(a.iso.resolve(), a.logs.resolve())
