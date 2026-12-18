#!/usr/bin/env python3
"""Test fresh UEFI/NVMe install, online CPUs, apps and disk-only persistence."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from test_bios_iso import Guest
from test_guest_console import recover_guest
from test_sized_install import verify_layout

MIB = 1024 * 1024
OVMF = Path("/usr/share/edk2/ovmf")
MARKER = b"STORAGE_COLD_BOOT_PASS"


def check_log(path, cpus):
    log = path.read_bytes()
    target = (f"[SMP] {cpus - 1}/{cpus - 1} AP(s) online".encode()
              if cpus > 1 else b"[SMP] Single CPU, skipping AP bring-up")
    assert target in log, f"Not all {cpus} configured vCPUs came online: {path}"
    assert not any(x in log for x in (b"KERNEL PANIC", b"PAGE FAULT",
                                     b"unexpected completion identity",
                                     b"controller not ready/fatal")), path
    assert log.count(b"completion deadline") == log.count(
        b"Read recovered after controller reset"), f"Unrecovered NVMe timeout: {path}"


def command(vm, line, expected=b""):
    vm.send(line.encode() + b"\r")
    out = vm.wait_for(b"OS> ", 80)
    assert expected in out, (line, out[-1600:])
    return out


def test(a, work):
    disk = work / "disk.raw"
    with disk.open("xb") as stream:
        stream.truncate(a.disk_mib * MIB)
    code = a.ovmf / "OVMF_CODE.fd"
    vars_file = work / "vars.fd"
    qemu = work / "qemu-profile"
    extra = (["-machine", "q35,smm=off", "-bios", str(a.ovmf/"OVMF.qemuvars.fd"),
              "-device", f"uefi-vars-x64,jsonfile={vars_file},force-secure-boot=on"]
             if a.secure_vars else [])
    qemu.write_text(
        "#!/usr/bin/env python3\n"
        "import os, sys\n"
        "a = sys.argv[1:]\n"
        f"a[a.index('-smp') + 1] = {str(a.cpus)!r}\n"
        f"q = {a.qemu!r}\n"
        f"extra = {extra!r}\n"
        "os.execv(q, [q, '-cpu', 'qemu64,+rdrand', *a, *extra])\n"
    )
    qemu.chmod(0o700)

    def guest(log, media=None):
        shutil.copyfile(a.secure_vars or a.ovmf / "OVMF_VARS.fd", vars_file)
        return Guest(log, str(qemu), disk, media, nvme=True,
                     nvme_serial="opertur-install", memory=a.ram_mib,
                     firmware=None if a.secure_vars else (code, vars_file), stay_on_shutdown=False,
                     accel="tcg,thread=" + a.tcg_threads)

    path = a.logs / "install.log"
    with path.open("wb") as log, guest(log, a.iso) as vm:
        if a.secure_vars:
            vm.wait_for(b"[BOOT] Loader: native UEFI (Secure Boot enforced by loader)", 120)
            vm.wait_for(f"[BOOT] Source revision: {a.revision}".encode())
        else:
            vm.wait_for(b"The highlighted entry", 90)
            vm.send(b"n")
        vm.wait_for(b"Type exactly INSTALL UEFI nvme0", 150)
        vm.send(b"INSTALL UEFI nvme0\r")
        vm.wait_for(b"Installation complete. Power off, remove the ISO", 480)
    check_log(path, a.cpus)
    subprocess.run(["sfdisk", "--verify", str(disk)], check=True)
    table = json.loads(subprocess.check_output(["sfdisk", "--json", str(disk)]))
    parts = table["partitiontable"]["partitions"]
    assert len(parts) == 2
    _, sb = verify_layout(disk, a.disk_mib * MIB // 512, parts[1])
    print("PASS installer, all CPUs, and GPT/SFS disk coverage", flush=True)

    for n in (1, 2):
        path = a.logs / f"cold-{n}.log"
        with path.open("wb") as log, guest(log) as vm:
            if a.secure_vars:
                vm.wait_for(b"[BOOT] Loader: native UEFI (Secure Boot enforced by loader)",120)
                vm.wait_for(b"[BOOT] Firmware: UEFI (serial disk mode)")
            vm.wait_for(b"[SFS] Mounted on 'nvme0p2'", 140)
            if a.secure_vars:
                vm.wait_for(b"ready as PID 1", 150)
            else:
                vm.wait_for(b"OS> ", 80)
            vm.send(b"echo INSTALL_PROFILE_READY\r")
            vm.wait_for(b"\r\nINSTALL_PROFILE_READY\r\n", 45)
            recover_guest(vm, 60)
            revision = f"Source revision: {a.revision}".encode() if a.secure_vars else b"OPERtur"
            command(vm, "version", revision)
            if a.secure_vars:
                state = command(vm, "cat /proc/1/status", b"Pid:\t1")
                assert b"Threads:\t1" in state and any(
                    marker in state for marker in (b"State:\tR (running)",b"State:\tS (sleeping)")),state

            info = command(vm, "df")
            match = re.search(rb"(?m)^nvme0p2\s+(\d+)\s+(\d+)\s+(\d+)", info)
            total = (sb[2] - sb[6]) // 2
            assert match and int(match[1]) == total, info
            command(vm, "run /hello-c.elf", b"=== ALL TESTS PASSED ===")
            command(vm, "run /hello-dyn.elf", b"=== hello-dyn ALL TESTS PASSED ===")
            if n == 1:
                command(vm, "writefile /qemu-profile-check " + MARKER.decode(),
                        b"writefile: ok")
            command(vm, "cat /qemu-profile-check", MARKER)
            vm.send(b"poweroff\r")
            vm.wait_for(b"System poweroff.", 40)
            assert vm.process.wait(timeout=25) == 0
        check_log(path, a.cpus)
        print(f"PASS cold boot {n}, {a.cpus} CPUs, programs and persisted writes; "
              f"filesystem {total} KiB, {int(match[3])} KiB free", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, required=True)
    p.add_argument("--logs", type=Path, required=True)
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--ovmf", type=Path, default=OVMF)
    p.add_argument("--cpus", type=int, default=16)
    p.add_argument("--ram-mib", type=int, default=1024)
    p.add_argument("--disk-mib", type=int, default=2048)
    p.add_argument("--tcg-threads", choices=("multi", "single"), default="multi")
    p.add_argument("--secure-vars", type=Path, help="enrolled disposable UEFI variables JSON")
    p.add_argument("--revision", help="exact expected source revision for the Secure Boot image")
    a = p.parse_args()
    if a.secure_vars:
        if not a.revision:
            p.error("--secure-vars requires --revision")
        a.secure_vars = a.secure_vars.resolve(strict=True)
    a.qemu = shutil.which(a.qemu)
    if not a.qemu:
        p.error("QEMU executable not found")
    a.iso = a.iso.resolve(strict=True)
    a.logs.mkdir(parents=True, exist_ok=False)
    with a.iso.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    print(f"ISO {digest}; q35 UEFI NVMe, TCG/{a.tcg_threads}, "
          f"{a.cpus} vCPUs, {a.ram_mib} MiB RAM, {a.disk_mib} MiB disk", flush=True)
    with tempfile.TemporaryDirectory(prefix="disk-", dir=a.logs) as temp:
        test(a, Path(temp).resolve())


if __name__ == "__main__":
    main()
