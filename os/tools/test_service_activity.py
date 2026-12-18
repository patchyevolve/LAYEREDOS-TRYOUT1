#!/usr/bin/env python3
"""Install only on scratch disks; test PID 1 activity and real link toggles."""
from pathlib import Path
import shutil
import sys
from test_bios_iso import Guest
from test_uefi_diag import QMP

w = Path(sys.argv[1])
ovmf = Path("/usr/share/edk2/ovmf")


def guest(log, disk, qmp=None, media=None):
    var = w / "vars.fd"
    shutil.copyfile(ovmf / "OVMF_VARS.fd", var)
    wrapper = w / "qemu-net"
    wrapper.write_text('#!/bin/sh\nexec qemu-system-x86_64 "$@" '
                       '-netdev user,id=fixture,restrict=on '
                       '-device e1000,netdev=fixture,id=eventnic\n')
    wrapper.chmod(0o700)
    return Guest(log, str(wrapper) if qmp else "qemu-system-x86_64",
                 disk, media, nvme=True, nvme_serial="opertur-install",
                 qmp=qmp, firmware=(ovmf / "OVMF_CODE.fd", var),
                 stay_on_shutdown=False, accel="tcg,thread=multi")


for mode in ("activity", "trace"):
    disk = w / (mode + ".raw")
    with disk.open("xb") as f:
        f.truncate(128 * 1024**2)
    with (w / (mode + "-install.log")).open("wb") as log:
        with guest(log, disk, media=w / (mode + ".iso")) as vm:
            vm.wait_for(b"The highlighted entry", 120)
            vm.send(b"n")
            vm.wait_for(b"Type exactly INSTALL UEFI nvme0", 160)
            vm.send(b"INSTALL UEFI nvme0\r")
            vm.wait_for(b"Installation complete. Power off, remove the ISO", 300)
    qmp = w / f"{mode}.sock"
    with (w / (mode + "-guest.log")).open("wb") as log, guest(log, disk, qmp=qmp) as vm:
        vm.wait_for(b"OS> ", 160)
        if mode == "activity":
            vm.wait_for(b"ACTIVITY LINK READY", 75)
            down, up = b"ACTIVITY LINK DOWN", b"ACTIVITY LINK UP"
        else:
            vm.wait_for(b"INIT: activity feed ready", 45)
            vm.send(b"touch /tmp/activity-trace-proof\r")
            vm.wait_for(b"INIT: fs 1 actor=", 35)
            down, up = b"INIT: link 1 down", b"INIT: link 1 up"
        with QMP(qmp) as mon:
            mon.execute("set_link", name="eventnic", up=False)
            vm.wait_for(down, 25)
            mon.execute("set_link", name="eventnic", up=True)
            vm.wait_for(up, 25)
        if mode == "activity":
            vm.wait_for(b"ACTIVITY ALL PASS", 20)
        vm.send(b"poweroff\r")
        vm.wait_for(b"System poweroff.", 40)
        assert vm.process.wait(timeout=20) == 0
    data = (w / (mode + "-guest.log")).read_bytes()
    assert not any(x in data for x in (b"ACTIVITY FAIL", b"KERNEL PANIC", b"PAGE FAULT")), mode
    if mode == "activity":
        assert b"ACTIVITY PASS filesystem, independent readers, overrun and permissions" in data
    print(f"PASS {mode}: installed PID 1 receives filesystem and e1000 link changes")
