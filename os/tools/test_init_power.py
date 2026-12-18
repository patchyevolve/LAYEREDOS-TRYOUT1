"""Stage 8: three real services, a retry, reverse-order shutdown and resumption."""
from pathlib import Path
import os
import shutil
import sys
from test_bios_iso import Guest


def check_in_order(data, terms):
    for term in terms:
        assert term in data, (term, data[-3200:])
        _, data = data.split(term, 1)


def test(iso, work, cpu):
    work.mkdir()
    disk, var, launch = (work/n for n in ("disk.raw", "vars.fd", "qemu"))
    with disk.open("xb") as f:
        f.truncate((2048 if cpu == 16 else 128) * 1024**2)
    launch.write_text(f'#!/bin/sh\nexec qemu-system-x86_64 "$@" -smp {cpu} -cpu qemu64,+rdrand\n')
    launch.chmod(0o700)
    ovmf = Path("/usr/share/edk2/ovmf")

    def vm(log, media=None):
        shutil.copyfile(ovmf/"OVMF_VARS.fd", var)
        # Install using one vCPU; exercise all configured CPUs at disk boot.
        return Guest(log, "qemu-system-x86_64" if media else str(launch), disk, media,
                     nvme=True, nvme_serial="opertur-install",
                     firmware=(ovmf/"OVMF_CODE.fd", var),
                     memory=1024 if cpu == 16 else 512,
                     stay_on_shutdown=False, accel="tcg,thread=multi")

    def cmd(g, line, marker=b""):
        g.send(line.encode() + b"\r")
        out = g.wait_for(b"OS> ", 55)
        assert marker in out, (line, out[-2200:])
        return out

    def turn_off(g, verb, final, services=False):
        g.send(verb.encode() + b"\r")
        out = g.wait_for(final, 130)
        finish = [b"INIT: supervisor and console reaped", b"[POWER] Block cache synced"]
        # The supervisor and PID 1 independently observe the same request.
        # Their first log messages need not be ordered relative to each other.
        check_in_order(out, [b"INIT: orderly power request received", *finish])
        if services:
            check_in_order(out, [b"SERVICED: requesting stop for gamma",
                                 b"SERVICED: requesting stop for beta",
                                 b"SERVICED: requesting stop for alpha",
                                 b"SERVICED: stopped cleanly", *finish])
        assert g.process.wait(timeout=25) == 0

    with (work/"install.log").open("wb") as log, vm(log, iso) as g:
        g.wait_for(b"The highlighted entry", 100)
        g.send(b"n")
        g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
        g.send(b"INSTALL UEFI nvme0\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO", 420)

    with (work/"setup.log").open("wb") as log, vm(log) as g:
        start = g.wait_for(b"OS> ", 170)
        if b"INIT: ready as PID 1" not in start:
            g.wait_for(b"INIT: ready as PID 1", 40)
        cmd(g, "run /power-fixture.elf", b"POWER AUTH PASS")
        cmd(g, "mkdir /etc")
        cmd(g, "cp /fixture.conf /etc/init.conf", b"->")
        cmd(g, "cat /etc/init.conf", b"env:ROLE=gamma")
        turn_off(g, "poweroff", b"System poweroff.")

    def all_services_restarted(g):
        start = g.wait_for(b"OS> ", 180)
        for mark in (b"SERVICED: starting beta attempt 2", b"SERVICED: ready beta",
                     b"SERVICED: ready gamma"):
            begin = start.find(b"SERVICED: beta exit 42")
            if begin < 0 or mark not in start[begin:]:
                start += g.wait_for(mark, 110) + mark
        check_in_order(start, [b"SERVICED: ready alpha", b"SERVICED: ready beta",
                               b"SERVICED: ready gamma", b"SERVICED: beta exit 42",
                               b"SERVICED: pausing gamma (dependency lost)",
                               b"SERVICED: starting beta attempt 2", b"SERVICED: ready beta",
                               b"SERVICED: ready gamma"])

    with (work/"shutdown.log").open("wb") as log, vm(log) as g:
        all_services_restarted(g)
        turn_off(g, "poweroff", b"System poweroff.", services=True)

    with (work/"reboot.log").open("wb") as log, vm(log) as g:
        all_services_restarted(g)
        trace = cmd(g, "cat /shutdown.trace", b"stop alpha")
        check_in_order(trace, [b"start alpha", b"start beta", b"start gamma",
                               b"fail beta", b"start beta",
                               b"stop gamma", b"stop beta", b"stop alpha"])
        # The next cold boot intentionally uses invalid config and enables the
        # optional userspace console. The old services still drain this boot.
        cmd(g, 'writefile /etc/init.conf "bad /missing.elf - 0"', b"writefile: ok")
        cmd(g, "writefile /init.console enabled", b"writefile: ok")
        turn_off(g, "reboot", b"System reboot.", services=True)

    with (work/"rescue.log").open("wb") as log, vm(log) as g:
        start = g.wait_for(b"USER> ", 180)
        if b"SERVICED: invalid configuration" not in start:
            g.wait_for(b"SERVICED: invalid configuration", 60)
        g.send(b"exit\r")
        g.wait_for(b"Recovery console restored.", 50)
        g.wait_for(b"OS> ", 30)
        cmd(g, "cat /shutdown.trace", b"stop alpha")
        turn_off(g, "poweroff", b"System poweroff.")

    if cpu == 1:
        with (work/"console-power.log").open("wb") as log, vm(log) as g:
            g.wait_for(b"USER> ", 160)
            turn_off(g, "poweroff", b"System poweroff.")
        print("PASS native console power command returns ownership to recovery", flush=True)

    for log in ("setup", "shutdown", "reboot", "rescue"):
        data = (work/(log+".log")).read_bytes()
        assert all(term not in data for term in (b"KERNEL PANIC", b"PAGE FAULT", b"[POWER] Disk sync failed"))
    print(f"PASS {cpu} vCPU: three-service readiness, running-worker retry, reverse stop, sync, reboot and recovery", flush=True)


if __name__ == "__main__":
    iso, logs = (Path(x).resolve() for x in sys.argv[1:3])
    logs.mkdir()
    for cpu in map(int, os.getenv("OPERTUR_INIT_POWER_PROFILES", "1,2,16").split(",")):
        test(iso, logs/str(cpu), cpu)
