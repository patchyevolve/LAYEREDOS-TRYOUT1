#!/usr/bin/env python3
"""Boot the generated UEFI/GPT payload using only a disposable NVMe disk."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

from test_bios_iso import Guest, checksum


def verify(args, scratch, logs):
    disk = scratch / "nvme.raw"
    subprocess.run([
        "xorriso", "-osirrox", "on", "-indev", str(args.iso),
        "-extract", "/boot/install-uefi.img", str(disk),
    ], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, check=True)
    disk.chmod(0o600)
    before = checksum(disk)
    variables = scratch / "OVMF_VARS.fd"

    def guest(log):
        shutil.copyfile(args.ovmf_vars, variables)
        return Guest(log, args.qemu, disk, nvme=True,
                     firmware=(args.ovmf_code, variables))

    def boot(g):
        g.wait_for(b"OPERtur installed GRUB platform: efi", 85)
        g.wait_for(b"queue depth 8")
        g.wait_for(b"[NVMe] Registered nvme0: NS1, 131072 sectors of 512 bytes")
        g.wait_for(b"[GPT] Partition nvme0p2:")
        g.wait_for(b"[SFS] Mounted on 'nvme0p2'")
        g.wait_for(b"OS> ")

    with (logs / "nvme-boot.log").open("wb") as log, guest(log) as g:
        boot(g)
        # GPT scanning validates the raw header and entry-array CRCs;
        # compare a known file after reading through the filesystem too.
        g.shell("cat /version.txt", b"Layered x86-64 Kernel")
        g.shell("run /hello-c.elf", b"=== ALL TESTS PASSED ===")
        g.shell("run /hello-dyn.elf", b"=== hello-dyn ALL TESTS PASSED ===")
        g.shell("echo NVME_COLD_BOOT_MARKER > /nvme-check", b"nvme-check")
        g.shell("cat /nvme-check", b"NVME_COLD_BOOT_MARKER")

    if checksum(disk) == before:
        raise RuntimeError("test write did not reach the host disk image")
    with (logs / "nvme-reboot.log").open("wb") as log, guest(log) as g:
        boot(g)
        g.shell("cat /nvme-check", b"NVME_COLD_BOOT_MARKER")
    print("PASS: q35 OVMF/GPT/NVMe disk-only boot, known reads, both ELF demos and cold reboot persistence")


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
    logs = args.logs or Path(tempfile.mkdtemp(prefix="opertur-nvme-logs-"))
    logs.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix="opertur-nvme-test-") as scratch:
            verify(args, Path(scratch), logs)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        if isinstance(exc, subprocess.CalledProcessError) and exc.stderr:
            print(exc.stderr.decode(errors="replace"))
        p.exit(1, f"FAIL: {exc}; serial logs: {logs}\n")


if __name__ == "__main__":
    main()
