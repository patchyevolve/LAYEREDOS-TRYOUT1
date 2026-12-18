#!/usr/bin/env python3
"""Exercise the UEFI ISO's direct NVMe installation path in QEMU TCG."""

import argparse
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from mk_uefi_disk import DISK_BYTES
from test_bios_iso import Guest, checksum

PROMPT = b"Type exactly INSTALL UEFI nvme0 and press Enter:"
NO_TARGET = b"No supported blank-size target or invalid image. Nothing written."
MENU = b"Install OPERtur (blank UEFI QEMU NVMe disk)"
MARKER = b"NVME_ISO_INSTALL_PERSISTED"


def check(args, tmp, logs):
    disk = tmp / "nvme.raw"
    other = tmp / "other.raw"
    variables = tmp / "OVMF_VARS.fd"

    def blank(path, size=DISK_BYTES):
        with path.open("wb") as output:
            output.truncate(size)

    def guest(log, iso=None, serial="opertur-install", **kwargs):
        shutil.copyfile(args.ovmf_vars, variables)
        return Guest(log, args.qemu, disk, iso, nvme=True, nvme_serial=serial,
                     firmware=(args.ovmf_code, variables), **kwargs)

    def select(g):
        menu = g.wait_for(b"The highlighted entry", 60)
        if MENU not in menu or b"BIOS ATA disk" in menu:
            raise RuntimeError("wrong GRUB menu for UEFI NVMe installation")
        g.send(b"n")
        g.wait_for(b"OPERtur UEFI NVMe Installer", 60)

    def unchanged(name, marker, action=None, diagnostic=None, **kwargs):
        before = [checksum(disk), checksum(other)]
        with (logs / f"nvme-{name}.log").open("wb") as log, guest(log, args.iso, **kwargs) as g:
            if diagnostic:
                menu = g.wait_for(b"The highlighted entry", 60)
                if MENU not in menu:
                    raise RuntimeError("NVMe installer entry missing")
                g.send(b"n")
                g.wait_for(diagnostic, 60)
                g.wait_for(b"OPERtur UEFI NVMe Installer")
            else:
                select(g)
            if action is not None:
                g.wait_for(PROMPT)
                g.send(action)
            g.wait_for(marker, 90)
        if before != [checksum(disk), checksum(other)]:
            raise RuntimeError(f"{name}: installer unexpectedly changed a disk")

    blank(other)
    blank(disk, DISK_BYTES // 2)
    unchanged("wrong-size", NO_TARGET)
    blank(disk)
    unchanged("wrong-serial", NO_TARGET, serial="generic-disk",
              diagnostic=b"Installer requires serial opertur-install")
    unchanged("two-controllers", NO_TARGET, extra_nvme=other,
              diagnostic=b"Installer refuses multiple NVMe controllers")
    unchanged("two-namespaces", NO_TARGET, extra_namespace=other,
              diagnostic=b"Installer refuses multiple active namespaces")
    unchanged("cancel", b"Cancelled. Nothing written.", action=b"\x1b")
    unchanged("wrong-confirmation", b"Cancelled. Nothing written.", action=b"INSTALL UEFI ata0\r")
    with disk.open("r+b") as f:
        f.seek(-512, 2)
        f.write(b"DO NOT OVERWRITE")
    unchanged("nonblank-tail", b"Refused nonblank disk. Nothing written.",
              action=b"INSTALL UEFI nvme0\r")
    print("PASS: wrong capacity, serial, confirmation, ambiguous targets and nonblank disk left unchanged",
          flush=True)

    blank(disk)
    with (logs / "nvme-install.log").open("wb") as log, guest(log, args.iso) as g:
        select(g)
        g.wait_for(PROMPT)
        g.send(b"INSTALL UEFI nvme0\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO, and boot the NVMe disk.", 180)

    payload = tmp / "expected.raw"
    subprocess.run(["xorriso", "-osirrox", "on", "-indev", str(args.iso),
                    "-extract", "/boot/install-uefi.img", str(payload)],
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, check=True)
    subprocess.run(["sfdisk", "--verify", str(disk)], check=True)
    gpt = json.loads(subprocess.check_output(["sfdisk", "--json", str(disk)]))["partitiontable"]
    esp, root = gpt["partitions"]
    if root["start"] + root["size"] - 1 != gpt["lastlba"]:
        raise RuntimeError("root partition does not fill the usable target")
    with disk.open("rb") as result, payload.open("rb") as template:
        offset, size = esp["start"] * 512, esp["size"] * 512
        result.seek(offset)
        template.seek(offset)
        while size:
            n = min(1024 * 1024, size)
            if result.read(n) != template.read(n):
                raise RuntimeError("installed EFI partition differs from the ISO payload")
            size -= n
        result.seek(root["start"] * 512 + 8)
        if int.from_bytes(result.read(4), "little") + 256 != root["size"]:
            raise RuntimeError("installed SFS is not sized for its partition")
    print("PASS: guest installed a sized GPT/SFS with the exact EFI payload to a blank NVMe disk", flush=True)

    def boot(g):
        g.wait_for(b"OPERtur installed GRUB platform: efi", 85)
        g.wait_for(b"[BOOT] Firmware: UEFI (serial disk mode)")
        g.wait_for(b"[SFS] Mounted on 'nvme0p2'")
        g.wait_for(b"OS> ")

    with (logs / "nvme-first-boot.log").open("wb") as log, guest(log) as g:
        boot(g)
        g.shell("run /hello-c.elf", b"=== ALL TESTS PASSED ===")
        g.shell("run /hello-dyn.elf", b"=== hello-dyn ALL TESTS PASSED ===")
        g.shell(f"echo {MARKER.decode()} > /nvme-install-check", b"nvme-install-check")
        g.shell("cat /nvme-install-check", MARKER)
    with (logs / "nvme-reboot.log").open("wb") as log, guest(log) as g:
        boot(g)
        g.shell("cat /nvme-install-check", MARKER)
    print("PASS: NVMe-only boot after ISO eject, both ELF demos, cold reboot persistence", flush=True)


def main():
    root = Path(__file__).resolve().parent.parent
    ovmf = Path("/usr/share/edk2/ovmf")
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, default=root / "opertur.iso")
    p.add_argument("--ovmf-code", type=Path, default=ovmf / "OVMF_CODE.fd")
    p.add_argument("--ovmf-vars", type=Path, default=ovmf / "OVMF_VARS.fd")
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--logs", type=Path)
    args = p.parse_args()
    logs = args.logs or Path(tempfile.mkdtemp(prefix="opertur-nvme-install-logs-"))
    logs.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix="opertur-nvme-install-") as tmp:
            check(args, Path(tmp), logs)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        if isinstance(exc, subprocess.CalledProcessError) and exc.stderr:
            print(exc.stderr.decode(errors="replace"))
        p.exit(1, f"FAIL: {exc}; serial logs: {logs}\n")


if __name__ == "__main__":
    main()
