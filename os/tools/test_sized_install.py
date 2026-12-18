#!/usr/bin/env python3
"""Verify whole-disk UEFI installs and persistent I/O near the end of SFS."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

from mksfs import JOURNAL_BLOCKS, SFS_DIRENT, SFS_INODE, SFS_MAGIC
from test_bios_iso import Guest, checksum

MIB = 1024 * 1024
SECTOR = 512
MARKER = b"CAPACITY_TEST_PERSISTED"
HIGH = b"HIGH_ADDRESS_WRITE_PERSISTED"
CASES = {
    "minimum-nvme": (48, 192, True, 0, None),
    "small-ide": (96, 256, False, 13, None),
    "large-nvme": (1201, 256, True, 7, None),
    "large-ide": (1201, 256, False, 3, None),
    "maximum-nvme": (32 * 1024, 256, True, 0, None),
    "maximum-ide": (32 * 1024, 256, False, 0, None),
    "refuse-tail": (96, 256, True, 0, -1),
    "refuse-middle": (96, 256, False, 0, 96 * MIB // (2 * SECTOR)),
}


def verify_layout(raw, capacity, root):
    assert root["name"] == "OPERtur-SFS"
    assert root["start"] + root["size"] == capacity - 33
    base = root["start"] * SECTOR
    with raw.open("rb") as f:
        f.seek(base)
        sb = struct.unpack_from("<9I", f.read(SECTOR))
        magic, inodes, total, imap, bitmap, table, data, root_inode, check = sb
        assert magic == SFS_MAGIC and total + JOURNAL_BLOCKS == root["size"]
        calculated = 0
        for word in sb[:-1]:
            calculated ^= word
        assert calculated == check
        assert 0 <= root_inode < inodes <= SECTOR * 8 and 0 < imap < bitmap < table < data < total
        assert (table - bitmap) * SECTOR * 8 >= total - data
        max_file_sectors = 12 + 128 + 128 * 128
        assert (inodes - 1) * max_file_sectors >= total - data
        f.seek(base + total * SECTOR)
        assert struct.unpack("<I", f.read(4))[0] == 0x4a524e4c
    return base, sb


def move_marker_to_last_data_sector(raw, base, sb):
    """Reposition a real one-block file in a powered-off test image only."""
    _, _, total, _, bitmap, table, data, root, _ = sb
    with raw.open("r+b") as f:
        stride = SECTOR // SFS_INODE.size

        def inode(idx):
            sector, slot = divmod(idx, stride)
            at = base + (table + sector) * SECTOR + slot * SFS_INODE.size
            f.seek(at)
            return at, SFS_INODE.unpack(f.read(SFS_INODE.size))

        def sec(n):
            f.seek(base + n * SECTOR)
            return f.read(SECTOR)

        _, directory = inode(root)
        assert directory[2] <= 12 * SECTOR, "fixture root directory unexpectedly large"
        root_bytes = b"".join(sec(pos) for pos in directory[3:15] if pos)
        matches = []
        for off in range(0, directory[2], SFS_DIRENT.size):
            idx, name = SFS_DIRENT.unpack_from(root_bytes, off)
            if name.split(b"\0", 1)[0] == b"sized-check":
                matches.append(idx)
        assert len(matches) == 1
        ino_offset, ino = inode(matches[0])
        assert 0 < ino[2] < SECTOR and all(n == 0 for n in ino[4:18])
        old, last = ino[3], total - 1
        assert data <= old < last and MARKER in sec(old)
        content = sec(old)

        def change(block, expect_used):
            index = block - data
            offset = base + bitmap * SECTOR + index // 8
            f.seek(offset)
            current = f.read(1)[0]
            mask = 1 << (index % 8)
            assert bool(current & mask) == expect_used
            f.seek(offset)
            f.write(bytes([current ^ mask]))

        change(last, False)
        change(old, True)
        f.seek(base + last * SECTOR)
        f.write(content)
        f.seek(ino_offset + 8)  # inode.direct[0]
        f.write(struct.pack("<I", last))
        return last


def install_case(args, work, logs, name):
    mib, memory, nvme, extra, refuse = CASES[name]
    work.mkdir()
    logdir = logs / name
    logdir.mkdir()
    raw = work / "disk.raw"
    capacity = mib * MIB // SECTOR + extra
    with raw.open("wb") as f:
        f.truncate(capacity * SECTOR)
        if refuse is not None:
            f.seek((refuse if refuse >= 0 else capacity + refuse) * SECTOR)
            f.write(b"KEEP_EXISTING_DATA")
    before = checksum(raw) if refuse is not None else None
    target = b"nvme0" if nvme else b"ata0"

    def guest(log, media=None):
        variables = work / "vars.fd"
        shutil.copyfile(args.ovmf_vars, variables)
        return Guest(log, args.qemu, raw, media, nvme=nvme, nvme_serial="opertur-install",
                     firmware=(args.ovmf_code, variables), machine="q35" if nvme else "pc",
                     memory=memory, stay_on_shutdown=False)

    def boot(g):
        g.wait_for(b"[SFS] Mounted on '" + target + b"p2'", 150)
        g.wait_for(b"OS> ", 60)

    def stop(g):
        g.send(b"poweroff\r")
        g.wait_for(b"System poweroff.", 30)
        assert g.process.wait(timeout=20) == 0

    with (logdir / "install.log").open("wb") as log, guest(log, args.iso) as g:
        g.wait_for(b"The highlighted entry", 90)
        g.send(b"n" if nvme else b"i")
        g.wait_for(b"Type exactly INSTALL UEFI " + target, 100)
        g.send(b"INSTALL UEFI " + target + b"\r")
        g.wait_for(b"Refused nonblank disk. Nothing written." if refuse is not None else
                   b"Installation complete. Power off, remove the ISO", args.install_timeout)
    if refuse is not None:
        assert checksum(raw) == before, "refused disk was modified"
        print(f"PASS {name}: nonblank disk refused and byte-for-byte unchanged", flush=True)
        return

    subprocess.run(["sfdisk", "--verify", str(raw)], check=True, stdout=subprocess.DEVNULL)
    table = json.loads(subprocess.check_output(["sfdisk", "--json", str(raw)]))["partitiontable"]
    assert len(table["partitions"]) == 2
    root = table["partitions"][1]
    base, sb = verify_layout(raw, capacity, root)
    with (logdir / "disk-first.log").open("wb") as log, guest(log) as g:
        boot(g)
        g.shell("run /hello-c.elf", b"=== ALL TESTS PASSED ===")
        g.send(b"df\r")
        output = g.wait_for(b"OS> ", 90)
        match = re.search(rb"(?m)^" + target + rb"p2\s+(\d+)\s+(\d+)\s+(\d+)", output)
        assert match and int(match[1]) == (sb[2] - sb[6]) // 2, output
        g.shell("writefile /sized-check " + MARKER.decode(), b"writefile: ok")
        stop(g)

    last = move_marker_to_last_data_sector(raw, base, sb)
    with (logdir / "disk-high.log").open("wb") as log, guest(log) as g:
        boot(g)
        g.shell("cat /sized-check", MARKER)
        g.shell("echo " + HIGH.decode() + " >> /sized-check", b"")
        g.shell("cat /sized-check", HIGH)
        stop(g)
    with raw.open("rb") as f:
        f.seek(base + last * SECTOR)
        assert HIGH in f.read(SECTOR), "write did not reach the last data sector"
    with (logdir / "disk-cold.log").open("wb") as log, guest(log) as g:
        boot(g)
        g.shell("cat /sized-check", HIGH)
    print(f"PASS {name}: {capacity} disk sectors, SFS covers all remaining GPT space; "
          f"last data sector {root['start'] + last} survived cold boot", flush=True)


def main():
    root = Path(__file__).resolve().parent.parent
    ovmf = Path("/usr/share/edk2/ovmf")
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, default=root / "opertur.iso")
    p.add_argument("--ovmf-code", type=Path, default=ovmf / "OVMF_CODE.fd")
    p.add_argument("--ovmf-vars", type=Path, default=ovmf / "OVMF_VARS.fd")
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--logs", type=Path)
    p.add_argument("--case", action="append", choices=CASES)
    p.add_argument("--jobs", type=int, default=2)
    p.add_argument("--install-timeout", type=int, default=5400)
    a = p.parse_args()
    a.iso = a.iso.resolve()
    logs = a.logs or Path(tempfile.mkdtemp(prefix="opertur-sizing-logs-"))
    logs.mkdir(parents=True, exist_ok=True)
    selected = a.case or [case for case in CASES if not case.startswith("maximum-")]
    try:
        with tempfile.TemporaryDirectory(prefix="opertur-whole-disk-") as tmp:
            with ThreadPoolExecutor(a.jobs) as pool:
                jobs = [pool.submit(install_case, a, Path(tmp) / name, logs, name)
                        for name in dict.fromkeys(selected)]
                for job in jobs:
                    job.result()
    except (OSError, RuntimeError, subprocess.SubprocessError, AssertionError) as exc:
        p.exit(1, f"FAIL: {exc}; logs: {logs}\n")


if __name__ == "__main__":
    main()
