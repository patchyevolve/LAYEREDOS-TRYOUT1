#!/usr/bin/env python3
"""BIOS ISO integration: live boot, nonblank refusal, install, and disk-only boot."""

import argparse
import hashlib
import os
from pathlib import Path
import select
import shutil
import socket
import subprocess
import tempfile
import time


class Guest:
    def __init__(self, log, qemu, disk, iso=None, monitor=None, firmware=None,
                 machine=None, nvme=False, nvme_serial="opertur-test",
                 extra_nvme=None, extra_namespace=None, qmp=None, memory=512,
                 stay_on_shutdown=True, accel="tcg", kernel=None):
        cmd = [
            qemu, "-accel", accel, "-machine", machine or ("q35" if firmware else "pc"),
            "-smp", "1", "-m", str(memory),
            "-display", "none", "-serial", "stdio", "-monitor",
            f"unix:{monitor},server=on,wait=off" if monitor else "none",
            "-nic", "none", "-no-reboot", "-boot", "d" if iso else "c",
        ]
        if stay_on_shutdown:
            cmd += ["-no-shutdown"]
        if qmp:
            cmd += ["-qmp", f"unix:{qmp},server=on,wait=off"]
        if nvme:
            cmd += ["-drive", f"file={disk},format=raw,if=none,id=nvme_test"]
            opts = f"nvme,id=nvme_ctrl,serial={nvme_serial},mqes=7"
            if extra_namespace:
                cmd += [
                    "-device", opts,
                    "-device", "nvme-ns,drive=nvme_test,nsid=1,bus=nvme_ctrl",
                    "-drive", f"file={extra_namespace},format=raw,if=none,id=ns_extra",
                    "-device", "nvme-ns,drive=ns_extra,nsid=2,bus=nvme_ctrl",
                ]
            else:
                cmd += ["-device", opts + ",drive=nvme_test"]
            if extra_nvme:
                cmd += [
                    "-drive", f"file={extra_nvme},format=raw,if=none,id=nvme_extra",
                    "-device", f"nvme,drive=nvme_extra,serial={nvme_serial}",
                ]
        else:
            cmd += ["-drive", f"file={disk},format=raw,if=ide"]
        if firmware:
            code, variables = firmware
            cmd += [
                "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={code}",
                "-drive", f"if=pflash,unit=1,format=raw,file={variables}",
            ]
        if iso:
            cmd += ["-cdrom", str(iso)]
        if kernel:
            cmd += ["-kernel", str(kernel)]
        self.log = log
        self.process = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, bufsize=0)
        self.pending = b""

    def __enter__(self):
        return self

    def __exit__(self, *_):
        p = self.process
        if p.poll() is None:
            p.terminate()
        try:
            p.wait(4)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
        p.stdin.close()
        p.stdout.close()

    def wait_for(self, marker, timeout=40):
        return self.wait_for_any((marker,), timeout)[1]

    def wait_for_any(self, markers, timeout=40):
        deadline = time.monotonic() + timeout
        while not any(marker in self.pending for marker in markers):
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.process.stdout], [], [], left)[0]:
                raise RuntimeError(f"timed out waiting for {markers!r}: {self.pending[-1000:]!r}")
            chunk = os.read(self.process.stdout.fileno(), 65536)
            if not chunk:
                raise RuntimeError(f"QEMU exited waiting for {markers!r}: {self.pending[-1000:]!r}")
            self.log.write(chunk)
            self.log.flush()
            self.pending += chunk
            if len(self.pending) > 2 * 1024 * 1024:
                raise RuntimeError(f"excessive guest output waiting for {markers!r}")
        marker = min((m for m in markers if m in self.pending), key=self.pending.index)
        previous, self.pending = self.pending.split(marker, 1)
        return marker, previous

    def send(self, data):
        self.process.stdin.write(data)
        self.process.stdin.flush()

    def shell(self, command, marker):
        self.send(command.encode() + b"\r")
        result = self.wait_for(b"OS> ", 20)
        if marker not in result or b"PAGE FAULT" in result:
            raise RuntimeError(f"{command!r} did not produce {marker!r}: {result[-1500:]!r}")

    def choose_install(self):
        self.wait_for(b"Install OPERtur (blank BIOS ATA disk)")
        self.send(b"i")
        self.wait_for(b"Type exactly INSTALL ata0 and press Enter:")


def checksum(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").digest()


def zero_disk(path):
    with path.open("wb") as stream:
        stream.truncate(32 * 1024 * 1024)


def check(args, scratch, logs):
    live_disk = scratch / "should-not-mount.sfs"
    shutil.copyfile(args.rootfs, live_disk)
    before = checksum(live_disk)
    with (logs / "iso-live.log").open("wb") as log, Guest(log, args.qemu, live_disk, args.iso) as g:
        g.wait_for(b"The highlighted entry")
        g.send(b"\r")
        g.wait_for(b"[BOOT] Loader: GRUB Multiboot2")
        g.wait_for(b"[SFS] Mounted on 'ramdisk'")
        g.wait_for(b"OS> ")
        g.shell("run /hello-c.elf", b"=== ALL TESTS PASSED ===")
    if checksum(live_disk) != before:
        raise RuntimeError("live boot modified the attached disk")
    print("PASS: GRUB BIOS live menu, RAM root, userspace, attached disk unchanged", flush=True)

    used = scratch / "nonblank.raw"
    zero_disk(used)
    with used.open("r+b") as f:
        f.seek(-512, os.SEEK_END)
        f.write(b"DO NOT OVERWRITE")
    before = checksum(used)
    with (logs / "iso-refusal.log").open("wb") as log, Guest(log, args.qemu, used, args.iso) as g:
        g.choose_install()
        g.send(b"INSTALL ata0\r")
        g.wait_for(b"Refused nonblank disk. Nothing written.", 90)
    if checksum(used) != before:
        raise RuntimeError("installer changed a nonblank disk")
    print("PASS: installer refuses nonzero data even at the end of the disk", flush=True)

    disk = scratch / "installed.raw"
    zero_disk(disk)
    before = checksum(disk)
    monitor = scratch / "keyboard.sock"
    with (logs / "iso-cancel.log").open("wb") as log, Guest(
            log, args.qemu, disk, args.iso, monitor=monitor) as g:
        g.wait_for(b"Install OPERtur (blank BIOS ATA disk)")
        with socket.socket(socket.AF_UNIX) as hmp:
            hmp.connect(str(monitor))
            hmp.sendall(b"sendkey i\n")
            g.wait_for(b"Type exactly INSTALL ata0 and press Enter:")
            hmp.sendall(b"sendkey esc\n")
            g.wait_for(b"Cancelled. Nothing written.")
    if checksum(disk) != before:
        raise RuntimeError("cancelling the installer changed the target")
    print("PASS: PS/2 keyboard selects Install and Escape cancels without writing", flush=True)

    with (logs / "iso-install.log").open("wb") as log, Guest(log, args.qemu, disk, args.iso) as g:
        g.choose_install()
        g.send(b"INSTALL ata0\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO", 130)
    print("PASS: menu installer writes and verifies the blank virtual ATA disk", flush=True)

    with (logs / "installed-first.log").open("wb") as log, Guest(log, args.qemu, disk) as g:
        g.wait_for(b"The highlighted entry")
        g.send(b"\r")
        g.wait_for(b"[BOOT] Loader: GRUB Multiboot2")
        g.wait_for(b"[SFS] Mounted on 'ata0p2'")
        g.wait_for(b"OS> ")
        g.shell("run /hello-c.elf", b"=== ALL TESTS PASSED ===")
        g.shell("echo ISO_INSTALL_PERSISTED > /installed-check", b"installed-check")
        g.shell("cat /installed-check", b"ISO_INSTALL_PERSISTED")
    with (logs / "installed-reboot.log").open("wb") as log, Guest(log, args.qemu, disk) as g:
        g.wait_for(b"The highlighted entry")
        g.send(b"\r")
        g.wait_for(b"[SFS] Mounted on 'ata0p2'")
        g.wait_for(b"OS> ")
        g.shell("cat /installed-check", b"ISO_INSTALL_PERSISTED")
    print("PASS: disk-only GRUB boot, ATA SFS, userspace, and persistence across reboot", flush=True)


def main():
    root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iso", type=Path, default=root / "opertur.iso")
    parser.add_argument("--rootfs", type=Path, default=root / "build" / "root.sfs")
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--logs", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="opertur-iso-test-") as tmp:
        logs = args.logs or Path(tmp)
        logs.mkdir(parents=True, exist_ok=True)
        try:
            check(args, Path(tmp), logs)
        except (OSError, RuntimeError) as exc:
            parser.exit(1, f"FAIL: {exc}\n")


if __name__ == "__main__":
    main()
