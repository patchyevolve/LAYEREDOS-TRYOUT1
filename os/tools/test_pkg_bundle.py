#!/usr/bin/env python3
"""Verify atomic visibility across actual QEMU process kills on scratch disks."""
from pathlib import Path
import json
import shutil
import subprocess
import sys
from test_bios_iso import Guest

out = Path(sys.argv[1])
pins = json.loads((out / "pins.json").read_text())
ovmf = Path("/usr/share/edk2/ovmf")
template = out / "template.raw"
with template.open("xb") as f:
    f.truncate(128 * 1024**2)
def guest(log, disk, media=None):
    var = out / "vars.fd"
    shutil.copyfile(ovmf / "OVMF_VARS.fd", var)
    return Guest(log, "qemu-system-x86_64", disk, media, nvme=True,
                 nvme_serial="opertur-install", firmware=(ovmf / "OVMF_CODE.fd", var),
                 stay_on_shutdown=False, accel="tcg,thread=multi")


def command(vm, line, expected):
    vm.send(line.encode() + b"\r")
    result = vm.wait_for(b"OS> ", 65)
    assert expected in result, (line, result[-4200:])
    return result


def stop(vm):
    vm.send(b"poweroff\r")
    vm.wait_for(b"System poweroff.", 40)
    assert vm.process.wait(timeout=20) == 0


def boot(log, disk):
    return guest(log, disk)


def run(vm, action, marker, archive="bundle.pkg"):
    return command(vm, f"run /pkg.elf {action} /{archive} {pins[archive]}", marker)


def visible(vm):
    command(vm, "run /pkg.elf info sample", b"installed bundle sample 2.0 (2 files)")
    members = command(vm, "run /pkg.elf members sample", b"member config")
    assert b"member readme" in members
    command(vm, "run /pkg.elf read sample config", b"CONFIG-MEMBER-EXACT")
    command(vm, "run /pkg.elf read sample readme", b"SECOND-MEMBER-EXACT")


with (out / "install.log").open("wb") as log, guest(log, template, out / "fixture.iso") as vm:
    vm.wait_for(b"The highlighted entry", 120)
    vm.send(b"n")
    vm.wait_for(b"Type exactly INSTALL UEFI nvme0", 160)
    vm.send(b"INSTALL UEFI nvme0\r")
    vm.wait_for(b"Installation complete. Power off, remove the ISO", 320)
with (out / "setup.log").open("wb") as log, boot(log, template) as vm:
    vm.wait_for(b"OS> ", 160)
    command(vm, "mkdir /packages", b"")
    run(vm, "verify", b"verified bundle sample 2.0 (2 files)")
    for archive in ("dub.pkg", "out.pkg"):
        run(vm, "verify", b"unsupported or invalid archive", archive)
    command(vm, "run /pkg.elf info sample", b"no matching verified installation")
    stop(vm)

for point in (1, 2):
    disk = out / f"cut-{point}.raw"
    subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, disk], check=True)
    with (out / f"cut-{point}.log").open("wb") as log, boot(log, disk) as vm:
        vm.wait_for(b"OS> ", 160)
        vm.send(f"run /pkg-cut.elf cut{point} /bundle.pkg {pins['bundle.pkg']}\r".encode())
        vm.wait_for(f"BUNDLE CUT {point}".encode(), 70)
        vm.process.kill()
        assert vm.process.wait(timeout=20) < 0
    with (out / f"recover-{point}.log").open("wb") as log, boot(log, disk) as vm:
        vm.wait_for(b"OS> ", 160)
        if point == 1:
            command(vm, "run /pkg.elf list", b"0 verified package(s)")
            command(vm, "run /pkg.elf read sample config", b"no matching verified bundle")
            run(vm, "recover", b"staging prefix differs", "other.pkg")
            run(vm, "recover", b"installed bundle sample 2.0 (2 files)")
        else:
            visible(vm)
            run(vm, "recover", b"bundle name already occupied", "other.pkg")
            run(vm, "recover", b"recovered bundle sample 2.0 (2 files)")
        visible(vm)
        stop(vm)
    with (out / f"cold-{point}.log").open("wb") as log, boot(log, disk) as vm:
        vm.wait_for(b"OS> ", 160)
        visible(vm)
        run(vm, "install", b"unoccupied name")
        command(vm, "run /pkg.elf remove sample", b"removed bundle sample")
        command(vm, "run /pkg.elf list", b"0 verified package(s)")
        stop(vm)
    print(f"PASS cut {point}: atomic visibility, pinned recovery, cold readback, and removal")
