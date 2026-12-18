"""Validate opt-in PID 1 console ownership and fallback."""
from pathlib import Path
import os
import shutil
import sys
import tempfile
import time
from test_bios_iso import Guest

ovmf = Path("/usr/share/edk2/ovmf")
iso, logs = (Path(s).resolve() for s in sys.argv[1:3])
logs.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="opertur-session-") as t:
    temp = Path(t)
    disk, nvram, launcher = temp/"disk.raw", temp/"vars.fd", temp/"qemu-console"
    cpus = int(os.environ.get("OPERTUR_CONSOLE_CPUS", "1"))
    assert cpus in (1, 2, 16)
    memory, capacity = (1024, 2048) if cpus == 16 else (256, 48)
    with disk.open("wb") as f:
        f.truncate(capacity * 1024 ** 2)
    launcher.write_text("#!/usr/bin/env python3\nimport os,sys\na=sys.argv[1:]\n"
                        f"a[a.index('-smp') + 1] = '{cpus}'\n"
                        "a[a.index('-serial')+1]='chardev:con'; a+=['-chardev','stdio,id=con,signal=off']\n"
                        "os.execvp('qemu-system-x86_64', ['qemu-system-x86_64', *a])\n")
    launcher.chmod(0o700)

    def guest(log, media=None):
        shutil.copyfile(ovmf/"OVMF_VARS.fd", nvram)
        exe = "qemu-system-x86_64" if media else str(launcher)
        return Guest(log, exe, disk, media, nvme=True,
                     nvme_serial="opertur-install", memory=memory,
                     firmware=(ovmf/"OVMF_CODE.fd", nvram), stay_on_shutdown=False)

    def wait_service_log(vm):
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            vm.send(b"cat /services.log\r")
            out = vm.wait_for(b"OS> ", 10)
            if b"hello-dyn ALL TESTS PASSED" in out:
                return
            time.sleep(0.4)
        raise AssertionError(f"supervisor completion marker not found: {out[-1500:]!r}")

    def shutdown(vm):
        vm.send(b"poweroff\r")
        vm.wait_for(b"System poweroff.", 30)
        assert vm.process.wait(timeout=20) == 0

    with (logs/"install.log").open("wb") as log, guest(log, iso) as vm:
        vm.wait_for(b"The highlighted entry", 90)
        vm.send(b"n")
        vm.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
        vm.send(b"INSTALL UEFI nvme0\r")
        vm.wait_for(b"Installation complete. Power off, remove the ISO", 540 if cpus == 16 else 180)
    with (logs/"opt-in.log").open("wb") as log, guest(log) as vm:
        vm.wait_for(b"OS> ", 100)
        vm.shell("writefile /init.autostart enabled", b"writefile: ok")
        vm.shell("writefile /init.console enabled", b"writefile: ok")
        vm.shell('writefile /etc/init.conf "hello /hello-dyn.elf - 0"', b"writefile: ok")
        shutdown(vm)
    with (logs/"native.log").open("wb") as log, guest(log) as vm:
        vm.wait_for(b"OPERtur native console", 160 if cpus == 16 else 120)
        vm.wait_for(b"USER> ", 30)
        vm.send(b"version\r")
        assert b"OPERtur userspace console" in vm.wait_for(b"USER> ", 30)
        vm.send(b"run /hello-c.elf\r")
        assert b"=== ALL TESTS PASSED ===" in vm.wait_for(b"USER> ", 50)
        vm.send(b"run /pipe-lifetime.elf\r")
        pipe_result = vm.wait_for(b"USER> ", 50)
        assert b"PIPE LIFETIME PASS" in pipe_result, pipe_result[-2000:]
        vm.send(b"run /console-signal.elf\r")
        vm.wait_for(b"FOREGROUND TEST READY", 35)
        vm.send(b"\x03")
        assert b"FOREGROUND CHILD HANDLED SIGINT" in vm.wait_for(b"USER> ", 35)
        vm.send(b"\x03")
        vm.send(b"version\r")
        assert b"OPERtur userspace console" in vm.wait_for(b"USER> ", 30)
        vm.send(b"exit\r")
        vm.wait_for(b"Recovery console restored.", 40)
        vm.wait_for(b"OS> ", 30)
        wait_service_log(vm)
        vm.send(b"rm /init.console\r")
        out = vm.wait_for(b"OS> ", 30)
        assert b"rm: failed" not in out
        vm.shell("cat /init.console", b"not found")
        shutdown(vm)
    with (logs/"fallback.log").open("wb") as log, guest(log) as vm:
        out = vm.wait_for(b"OS> ", 160 if cpus == 16 else 120)
        assert b"USER> " not in out
        wait_service_log(vm)
        shutdown(vm)
print("PASS supervised console, foreground input, program launch and kernel recovery", flush=True)
