#!/usr/bin/env python3
"""Exercise bulk SFS writes and disk-full handling with real UEFI VM installs."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

from mk_bios_iso import build
from mksfs import (BOOT_ELFS, BOOT_TEXT, JOURNAL_BLOCKS,
                   SFS_INODE, build_boot_sfs, build_sfs)
from test_bios_iso import Guest

MIB = 1024 * 1024
ROOT = Path(__file__).resolve().parent.parent


def seed_occupied_root(raw, root, work):
    """Use only on a test disk, after independently validating installer GPT."""
    scratch = work / "populated.sfs"
    build_dir = ROOT / "build"
    files = {name: (build_dir / elf).read_bytes() for name, elf in BOOT_ELFS.items()}
    files.update(BOOT_TEXT)
    files["capacity-test.elf"] = (build_dir / "sfs-capacity-c.elf").read_bytes()
    files.update({f"seed-{i:02}": bytes([i + 1]) * 8 * MIB for i in range(33)})
    # Build only the occupied prefix with the same reserved bitmap geometry.
    # This keeps fixture scratch usage to ~280 MiB instead of a second full
    # 1 GiB allocation. Grow its free bitmap and move the clean journal.
    build_sfs(files, scratch, 280 * MIB // 512, root["size"])
    base = root["start"] * 512
    with raw.open("r+b") as disk, scratch.open("rb") as image:
        header = bytearray(image.read(512))
        _, _, seed_blocks, _, bmap, table, data, _, checksum = struct.unpack_from("<9I", header)
        blocks = root["size"] - JOURNAL_BLOCKS
        assert blocks >= seed_blocks
        image.seek(bmap * 512)
        bits = bytearray(image.read((table - bmap) * 512))
        first, last = seed_blocks - data, blocks - data
        assert last <= len(bits) * 8
        for i in range(first // 8, (last + 7) // 8):
            lo, hi = max(first - i * 8, 0), min(last - i * 8, 8)
            bits[i] &= 0xff ^ (((1 << hi) - 1) & ~((1 << lo) - 1))
        struct.pack_into("<I", header, 8, blocks)
        struct.pack_into("<I", header, 32, checksum ^ seed_blocks ^ blocks)
        disk.seek(base)
        disk.write(header)
        image.seek(512)
        left = (seed_blocks - 1) * 512
        while left:
            chunk = image.read(min(MIB, left))
            if not chunk:
                raise RuntimeError("SFS fixture prefix was truncated")
            disk.write(chunk)
            left -= len(chunk)
        disk.seek(base + blocks * 512)
        disk.write(image.read(JOURNAL_BLOCKS * 512))
        disk.seek(base + bmap * 512)
        disk.write(bits)
    scratch.unlink()


def assert_placement(raw, root):
    """Check the guest-created file owns physical data beyond old 256 MiB."""
    with raw.open("rb") as disk:
        base = root["start"] * 512
        disk.seek(base)
        sb = struct.unpack("<9I", disk.read(36))
        stride = 512 // SFS_INODE.size

        def inode(idx):
            disk.seek(base + (sb[5] + idx // stride) * 512 + (idx % stride) * SFS_INODE.size)
            return SFS_INODE.unpack(disk.read(SFS_INODE.size))

        rd = inode(0)
        # This fixture has fewer than 80 root entries (all in direct blocks).
        entries = b""
        for ptr in rd[3:15]:
            if not ptr:
                break
            disk.seek(base + ptr * 512)
            entries += disk.read(512)
        for pos in range(0, rd[2], 68):
            idx, name = struct.unpack_from("<I64s", entries, pos)
            if name.split(b"\0", 1)[0] == b"capacity-high":
                f = inode(idx)
                assert f[2] == 2 * MIB and f[3] * 512 > 256 * MIB, f
                return
        raise AssertionError("missing guest-created high-block file")


def check(args, work, iso, logs, small):
    name = "full" if small else "bulk"
    nvme = args.disk == "nvme"
    dev = args.disk if nvme else "ata"
    target = f"{dev}0".encode()
    work.mkdir()
    raw = work / "disk.raw"
    with raw.open("wb") as f:
        f.truncate((48 if small else 1200) * MIB)

    def guest(phase, media=None):
        vars_path = work / "vars.fd"
        shutil.copyfile(args.ovmf_vars, vars_path)
        return Guest(phase, args.qemu, raw, media, nvme=nvme, machine="q35" if nvme else "pc",
                     nvme_serial="opertur-install", firmware=(args.ovmf_code, vars_path),
                     stay_on_shutdown=False, accel="tcg" if media else args.installed_accel)

    def boot(g):
        g.wait_for(b"[SFS] Mounted on '" + target + b"p2'", 100)
        g.wait_for(b"OS> ")

    def capacity(g):
        g.send(b"df\r")
        output = g.wait_for(b"OS> ", 45)
        match = re.search(rb"(?m)^" + target + rb"p2\s+(\d+)\s+(\d+)\s+(\d+)", output)
        if not match:
            raise RuntimeError(f"df did not show SFS: {output!r}")
        return tuple(map(int, match.groups()))

    def run(g, marker):
        g.send(b"run /capacity-test.elf\r")
        # Bound time between progress messages instead of the entire transfer.
        last = 0
        while True:
            g.wait_for(b"CAPACITY ", 300)
            status = g.wait_for(b"\n", 20)
            if marker in status:
                break
            if not status.startswith((b"read ", b"wrote ")):
                raise RuntimeError(f"unexpected status: {status!r}")
            progress = int(status.split()[1])
            if progress <= last:
                raise RuntimeError(f"storage test stopped advancing: {status!r}")
            last = progress
        g.wait_for(b"OS> ", 30)

    with (logs / f"{name}-install.log").open("wb") as log, guest(log, iso) as g:
        g.wait_for(b"The highlighted entry", 75)
        g.send(b"n" if nvme else b"i")
        g.wait_for(b"Type exactly INSTALL UEFI " + target, 90)
        g.send(b"INSTALL UEFI " + target + b"\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO", 300)
    subprocess.run(["sfdisk", "--verify", str(raw)], check=True, stdout=subprocess.DEVNULL)
    root = json.loads(subprocess.check_output(["sfdisk", "--json", str(raw)]))["partitiontable"]["partitions"][1]
    if not small:
        assert root["start"] + root["size"] == 1200 * MIB // 512 - 33
        with raw.open("rb") as f:
            f.seek(root["start"] * 512)
            sb = f.read(512)
            blocks = int.from_bytes(sb[8:12], "little")
            data_start = int.from_bytes(sb[24:28], "little")
            assert (blocks - data_start) * 512 > 1024 * MIB

    seeded = not small and args.seeded_bulk
    if seeded:
        seed_occupied_root(raw, root, work)
    with (logs / f"{name}-write.log").open("wb") as log, guest(log) as g:
        boot(g)
        if small:
            g.shell("writefile /space-guard PRESERVE_THIS_FILE", b"writefile: ok")
            g.shell("touch /cap-small", b"")
            g.shell("touch /space-probe", b"")
            g.shell("writefile /space-release RESERVED_BLOCK", b"writefile: ok")
            run(g, b"ENOSPC preserved file length")
            assert capacity(g)[2] == 0
            g.shell("cat /space-guard", b"PRESERVE_THIS_FILE")
            g.shell("writefile /space-probe SHOULD_NOT_FIT", b"writefile: failed")
            g.shell("echo SHOULD_NOT_FIT > /space-probe", b"redirection failed")
        elif seeded:
            assert capacity(g)[0] > 1024 * 1024
            g.shell("touch /cap-seeded", b"")
            run(g, b"WROTE HIGH BLOCKS")
            g.shell("touch /cap-verify", b"")
            run(g, b"VERIFIED HIGH BLOCKS")
        else:
            assert capacity(g)[2] > 1024 * 1024
            run(g, b"WROTE 272 MiB")
            g.shell("touch /cap-verify", b"")
            run(g, b"VERIFIED 272 MiB")
        g.send(b"poweroff\r")
        g.wait_for(b"System poweroff.", 30)
        if g.process.wait(timeout=20) != 0:
            raise RuntimeError("guest did not power off cleanly")

    if seeded:
        assert_placement(raw, root)
    with (logs / f"{name}-cold.log").open("wb") as log, guest(log) as g:
        boot(g)
        if small:
            g.shell("cat /space-guard", b"PRESERVE_THIS_FILE")
            g.shell("rm /space-release", b"")
            g.shell("writefile /space-probe REUSED_AFTER_FULL", b"writefile: ok")
            g.shell("cat /space-probe", b"REUSED_AFTER_FULL")
        else:
            run(g, b"VERIFIED HIGH BLOCKS" if seeded else b"VERIFIED 272 MiB")
    print(f"PASS: {name} VM, disk-only cold boot and contents verified", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    ovmf = Path("/usr/share/edk2/ovmf")
    p.add_argument("--ovmf-code", type=Path, default=ovmf / "OVMF_CODE.fd")
    p.add_argument("--ovmf-vars", type=Path, default=ovmf / "OVMF_VARS.fd")
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--logs", type=Path, required=True)
    p.add_argument("--installed-accel", choices=("tcg", "kvm"), default="tcg",
                   help="run installed guests with KVM when /dev/kvm is available")
    p.add_argument("--seeded-bulk", action="store_true",
                   help="prefill 264 MiB offline, then write and verify high blocks in the guest")
    p.add_argument("--disk", choices=("nvme", "ide"), default="nvme")
    p.add_argument("--only", choices=("full", "bulk"))
    args = p.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    kernels = ROOT / "build"
    with tempfile.TemporaryDirectory(prefix="opertur-cap-test-") as tmp:
        scratch = Path(tmp)
        sfs, iso = scratch / "test.sfs", scratch / "test.iso"
        build_boot_sfs(kernels, sfs, {"capacity-test.elf": (kernels / "sfs-capacity-c.elf").read_bytes()})
        build(kernels / "kernel.elf", sfs, iso, ROOT / "boot/grub.cfg",
              uefi_kernel=kernels / "kernel-uefi.elf")
        with ThreadPoolExecutor(2) as pool:
            jobs = [pool.submit(check, args, scratch / kind, iso, args.logs, kind == "full")
                    for kind in ("full", "bulk") if args.only in (None, kind)]
            for job in jobs:
                job.result()


if __name__ == "__main__":
    main()
