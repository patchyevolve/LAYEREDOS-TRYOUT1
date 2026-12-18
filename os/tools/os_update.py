#!/usr/bin/env python3
"""Stage a signed OPERtur boot image on a stopped, update-capable QEMU VM."""
import argparse
import fcntl
import os
from pathlib import Path
import stat
import struct
import subprocess
import zlib

SECTOR = 512
ESP_START, ESP_END = 2048, 83967
META = (12288, 12296)
SLOT = (16384, 49152)
SLOT_MAX = (16 << 20) - SECTOR
MAGIC = 0x3154414455504F
STABLE, ARMED, ATTEMPTED = 0, 1, 2
FORMAT = struct.Struct("<QQII2II4xQ464x")


def raw_read(f, lba, size=SECTOR):
    f.seek(lba * SECTOR)
    return f.read(size)


def raw_write(f, lba, data):
    f.seek(lba * SECTOR)
    if f.write(data) != len(data):
        raise OSError("short disk write")


def encode(seq, active, phase, sizes, accepted=0):
    empty = FORMAT.pack(MAGIC, seq, active, phase, *sizes, 0, accepted)
    return FORMAT.pack(MAGIC, seq, active, phase, *sizes, zlib.crc32(empty), accepted)


def decode(data):
    if len(data) != SECTOR:
        return None
    magic, seq, active, phase, sa, sb, crc, _ = FORMAT.unpack(data)
    if (magic != MAGIC or not 0 < seq < (1 << 64) - 1 or active not in (0, 1)
            or phase not in (STABLE, ARMED, ATTEMPTED) or max(sa, sb) > SLOT_MAX
            or not (sa, sb)[active] or phase and not (sa, sb)[1 - active]
            or zlib.crc32(data[:32] + bytes(4) + data[36:]) != crc):
        return None
    return seq, active, phase, (sa, sb)


def state(f):
    hdr = raw_read(f, 1)
    table = raw_read(f, 2, 128 * 128)
    if (hdr[:8] != b"EFI PART" or struct.unpack_from("<QIII", hdr, 72)[:3] != (2, 128, 128)
            or struct.unpack_from("<I", hdr, 16)[0] != zlib.crc32(hdr[:16] + bytes(4) + hdr[20:92])
            or struct.unpack_from("<I", hdr, 88)[0] != zlib.crc32(table)
            or table[:16].hex() != "28732ac11ff8d211ba4b00a0c93ec93b"
            or struct.unpack_from("<QQ", table, 32) != (ESP_START, ESP_END)):
        raise ValueError("not an OPERtur A/B NVMe disk")
    candidates = [(r, i) for i, addr in enumerate(META)
                  if (r := decode(raw_read(f, ESP_START + addr)))]
    if not candidates or len(candidates) == 2 and candidates[0][0][0] == candidates[1][0][0]:
        raise ValueError("missing or ambiguous A/B state")
    return max(candidates)


def checked_image(image):
    with image.open("rb") as f:
        data = f.read(SLOT_MAX + 1)
    if not 0 < len(data) <= SLOT_MAX or data[:2] != b"MZ":
        raise ValueError("update must be a bounded PE/COFF program")
    return data


def durable(f):
    f.flush()
    os.fsync(f.fileno())


def initialize(disk, initial):
    data = checked_image(initial)
    with disk.open("r+b", buffering=0) as f:
        raw_write(f, ESP_START + SLOT[0], data)
        raw_write(f, ESP_START + META[0], encode(1, 0, STABLE, (len(data), 0)))
        durable(f)


def stage(f, data):
    (seq, active, phase, sizes), current = state(f)
    if phase != STABLE or seq >= (1 << 64) - 2:
        raise ValueError("another trial is pending; boot the existing VM first")
    slot = 1 - active
    raw_write(f, ESP_START + SLOT[slot], data)
    durable(f)
    if raw_read(f, ESP_START + SLOT[slot], len(data)) != data:
        raise OSError("slot readback mismatch; keeping the current boot slot")
    sizes = list(sizes)
    sizes[slot] = len(data)
    accepted = struct.unpack_from("<Q", raw_read(f, ESP_START + META[current]), 40)[0]
    record = encode(seq + 1, active, ARMED, sizes, accepted)
    raw_write(f, ESP_START + META[1-current], record)
    durable(f)
    if raw_read(f, ESP_START + META[1-current]) != record:
        raise OSError("trial record readback mismatch")
    return slot


def authenticated(data, signature, certificate):
    public = subprocess.check_output(["openssl", "x509", "-in", certificate,
                                      "-noout", "-pubkey"])
    # Feed an immutable copy to OpenSSL; verify exactly the bytes staged.
    with os.fdopen(os.memfd_create("opertur-update-pub"), "wb") as key:
        key.write(public)
        key.flush()
        result = subprocess.run(["openssl", "dgst", "-sha256", "-verify",
                                 f"/proc/self/fd/{key.fileno()}", "-signature", signature],
                                input=data, stdout=subprocess.DEVNULL, pass_fds=(key.fileno(),))
    if result.returncode:
        raise ValueError("update signature invalid; disk not opened")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--disk", type=Path, default=Path("secure-test-nvme.raw"))
    p.add_argument("--certificate", type=Path, required=True,
                   help="trusted update-signing PEM certificate, not supplied by the update")
    p.add_argument("--signature", type=Path, required=True)
    p.add_argument("image", type=Path)
    a = p.parse_args()
    try:
        data = checked_image(a.image)
        authenticated(data, a.signature, a.certificate)
        if a.disk.name != "secure-test-nvme.raw":
            raise ValueError("only the kit-local secure-test-nvme.raw is supported")
        with (a.disk.parent / ".secure-test.lock").open("ab") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            fd = os.open(a.disk, os.O_RDWR | os.O_NOFOLLOW | os.O_NONBLOCK)
            with os.fdopen(fd, "r+b", buffering=0) as f:
                if not stat.S_ISREG(os.fstat(f.fileno()).st_mode):
                    raise ValueError("refusing a non-regular VM disk")
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                slot = stage(f, data)
        print(f"Staged signed slot {'AB'[slot]} for one trial boot. Normal data is unchanged.")
    except (OSError, ValueError, subprocess.CalledProcessError) as e:
        p.exit(1, f"Update not staged: {e}\n")


if __name__ == "__main__":
    main()
