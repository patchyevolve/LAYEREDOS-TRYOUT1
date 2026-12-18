#!/usr/bin/env python3
"""Exercise owned service shutdown and reaping on fresh UEFI NVMe fixtures."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import time
from test_bios_iso import Guest

iso, work = map(Path, sys.argv[1:3])
supplied_template = Path(sys.argv[3]) if len(sys.argv) > 3 else None
profiles = tuple(map(int, sys.argv[4:])) if len(sys.argv) > 4 else (1, 16)
threads = os.environ.get("OPERTUR_LIFECYCLE_TCG_THREADS", "multi")
if threads not in ("multi", "single"):
    raise ValueError("OPERTUR_LIFECYCLE_TCG_THREADS must be multi or single")
work.mkdir()
ovmf = Path("/usr/share/edk2/ovmf")
template = supplied_template or work / "template.raw"
if not supplied_template:
    with template.open("xb") as f:
        f.truncate(2 * 1024**3)


def guest(log, disk, cpu, media=None):
    var = work / f"vars-{cpu}.fd"
    shutil.copyfile(ovmf / "OVMF_VARS.fd", var)
    wrapper = work / f"qemu-{cpu}"
    wrapper.write_text(f'#!/bin/sh\nexec qemu-system-x86_64 "$@" -smp {cpu} -cpu qemu64,+rdrand\n')
    wrapper.chmod(0o700)
    return Guest(log, str(wrapper), disk, media, nvme=True, nvme_serial="opertur-install",
                 firmware=(ovmf / "OVMF_CODE.fd", var), memory=1024 if cpu == 16 else 512,
                 stay_on_shutdown=False, accel="tcg,thread=" + threads)


def command(vm, line, marker):
    vm.send(line.encode() + b"\r")
    result = vm.wait_for(b"OS> ", 55)
    assert marker in result, (line, result[-3500:])
    return result


def stop(vm):
    vm.send(b"poweroff\r")
    vm.wait_for(b"System poweroff.", 45)
    assert vm.process.wait(timeout=25) == 0


if not supplied_template:
    with (work / "install.log").open("wb") as log, guest(log, template, 1, iso) as vm:
        vm.wait_for(b"The highlighted entry", 120)
        vm.send(b"n")
        vm.wait_for(b"Type exactly INSTALL UEFI nvme0", 170)
        vm.send(b"INSTALL UEFI nvme0\r")
        vm.wait_for(b"Installation complete. Power off, remove the ISO", 480)
    print("PASS fixture installed once on a blank 2 GiB disk")

for cpu in profiles:
    disk = work / f"disk-{cpu}.raw"
    subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, disk], check=True)
    logpath = work / f"stop-{cpu}.log"
    with logpath.open("wb") as log, guest(log, disk, cpu) as vm:
        start = vm.wait_for(b"OS> ", 150)
        assert b"Starting opt-in supervisor" in start
        # Don't measure shutdown until the asynchronous supervisor is running.
        if b"SERVICED: starting hung attempt 1" not in start:
            vm.wait_for(b"SERVICED: starting hung attempt 1", 100)
        command(vm, "echo SHELL_OK_WHILE_HUNG", b"\r\nSHELL_OK_WHILE_HUNG\r\n")
        # Wait for the worker to finish fork/exec before loading the
        # unrelated controller. The tested race is stop vs. a live worker.
        startup_done = time.monotonic() + 50
        while b"lifecycle.pids" not in command(vm, "ls /tmp", b""):
            assert time.monotonic() < startup_done, "worker failed to reach steady state"
            time.sleep(0.4)
        command(vm, "run /life.elf request", b"LIFECYCLE PASS leader and descendant gone")
        command(vm, "echo SHELL_OK_AFTER_STOP", b"\r\nSHELL_OK_AFTER_STOP\r\n")
        command(vm, "rm /services.autostart", b"")
        stop(vm)
    data = logpath.read_bytes()
    assert b"forcing service group hung after grace period" in data and b"stop result hung exit 137" in data
    assert b"not fully stopped" not in data and b"starting hung attempt 2" not in data
    if cpu == 16:
        assert b"[SMP] 15/15 AP(s) online" in data
    print(f"PASS {cpu} vCPU TCG/{threads}: recovery shell, owned group kill, reaping, unrelated controller and no restart")

    with (work / f"deadlines-{cpu}.log").open("wb") as log, guest(log, disk, cpu) as vm:
        vm.wait_for(b"OS> ", 150)
        command(vm, 'writefile /services.conf "startup /life.elf - 0"', b"writefile: ok")
        result = command(vm, "run /serviced.elf", b"startup deadline exceeded for startup")
        assert b"forcing service group startup" in result and b"stop result startup exit 137" in result
        command(vm, "run /life.elf check", b"LIFECYCLE PASS leader and descendant gone")
        command(vm, "rm /tmp/lifecycle.pids", b"")
        command(vm, 'writefile /services.conf "orphan /life.elf - 0 background env:ROLE=orphan"', b"writefile: ok")
        result = command(vm, "run /serviced.elf", b"forcing service group orphan")
        assert b"not fully stopped" not in result
        command(vm, "run /life.elf check", b"LIFECYCLE PASS leader and descendant gone")
        if cpu == 16:
            vm.send(b"run /handoff.elf\r")
            vm.wait_for(b"SMP HANDOFF PASS: all 15 APs, migration, stack and reaping", 115)
            vm.wait_for(b"OS> ", 55)
            print(f"PASS 16 vCPU TCG/{threads}: fork/migrate/wait across all application CPUs")
        stop(vm)
    print(f"PASS {cpu} vCPU TCG/{threads}: one-shot startup timeout and cleanup after leader exit")
    for name in ("stop", "deadlines"):
        data = (work / f"{name}-{cpu}.log").read_bytes()
        assert all(x not in data for x in (b"[EXIT] WARN", b"PAGE FAULT", b"KERNEL PANIC"))
