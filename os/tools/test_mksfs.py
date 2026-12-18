#!/usr/bin/env python3
"""Wire-format regressions for the SFS image builder."""

from pathlib import Path
import random
import struct
import tempfile
import unittest

from mksfs import BOOT_ELFS, BOOT_TEXT, build_sfs


def read_root(image):
    """Read the image using SFS's fixed on-disk geometry, independently of mksfs."""
    def want(condition, reason):
        if not condition:
            raise AssertionError(reason)

    fields = struct.unpack_from("<9I", image)
    magic, inode_count, usable, imap, bmap, table, data_start, root, _ = fields
    want(magic == 0x53465302 and root == 0, "bad superblock")
    want(inode_count == 1024 and imap == 1 and table >= bmap + (usable + 4095) // 4096
         and data_start == table + (inode_count + 4) // 5, "incorrect metadata geometry")
    want(len(image) == (usable + 256) * 512, "journal reservation mismatch")
    checksum = 0
    for value in struct.unpack_from("<128I", image):
        checksum ^= value
    want(checksum == 0, "superblock checksum mismatch")
    journal = struct.unpack_from("<128I", image, usable * 512)
    want(journal[:5] == (0x4A524E4C, 1, 0, 0, 0), "journal not initialized")
    checksum = 0xDEADBEEF
    for value in journal:
        checksum ^= value
    want(checksum == 0, "journal checksum mismatch")
    claimed = set()

    def use(block):
        want(data_start <= block < usable, f"data/pointer sector outside data area: {block}")
        want(block not in claimed, f"shared sector {block}")
        claimed.add(block)
        return image[block * 512:(block + 1) * 512]

    def pointers(block):
        return struct.unpack("<128I", use(block))

    def inode_bytes(inum, expected_type):
        want(inum < inode_count and image[imap * 512 + inum // 8] & (1 << (inum % 8)),
             f"inode {inum} not allocated")
        sector, slot = divmod(inum, 5)
        offset = (table + sector) * 512 + slot * 88
        kind, _, size = struct.unpack_from("<HHI", image, offset)
        want(kind == expected_type, f"inode {inum} has unexpected type {kind}")
        want(struct.unpack_from("<I", image, offset + 80)[0] == 1, "link count not set")
        direct = struct.unpack_from("<12I", image, offset + 8)
        single, double, triple = struct.unpack_from("<3I", image, offset + 56)
        count = (size + 511) // 512
        blocks = list(direct[:min(count, 12)])

        def walk(block, count, depth):
            if depth == 0:
                return [block]
            step = 128 ** (depth - 1)
            result = []
            for child in pointers(block)[:(count + step - 1) // step]:
                result.extend(walk(child, min(count, step), depth - 1))
                count -= step
            return result

        remaining = max(count - 12, 0)
        for depth, ptr in enumerate((single, double, triple), 1):
            use_count = min(remaining, 128 ** depth)
            if use_count:
                blocks.extend(walk(ptr, use_count, depth))
            else:
                want(ptr == 0, "unexpected unused indirect tree")
            remaining -= use_count
        return b"".join(use(block) for block in blocks)[:size]

    directory = inode_bytes(root, 2)
    entries = {}
    for inum, raw_name in struct.iter_unpack("<I64s", directory):
        name = raw_name.split(b"\x00", 1)[0].decode()
        want(inum != 0, "root directory contains an inode-zero sentinel")
        want(name not in entries, f"duplicate dirent {name}")
        entries[name] = inode_bytes(inum, 1)

    for bit in range((table - bmap) * 4096):
        allocated = bool(image[bmap * 512 + bit // 8] & (1 << (bit % 8)))
        want(allocated == (data_start + bit in claimed or data_start + bit >= usable),
             f"data bitmap disagrees at relative sector {bit}")
    for bit in range((bmap - imap) * 4096):
        allocated = bool(image[imap * 512 + bit // 8] & (1 << (bit % 8)))
        want(allocated == (bit <= len(entries) or bit >= inode_count),
             f"inode bitmap disagrees at index {bit}")
    return entries


class SFSImageTests(unittest.TestCase):
    def roundtrip(self, files):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / "test.sfs"
            build_sfs(files, path, max(4096, sum((len(data) + 511) // 512 for data in files.values()) + 1024))
            self.assertEqual(read_root(path.read_bytes()), files)

    def test_direct_single_and_double_indirect_boundaries(self):
        rng = random.Random(42)
        sizes = (0, 1, 6143, 6144, 6145, 71679, 71680, 71681, 137217)
        self.roundtrip({f"size-{size}": rng.randbytes(size) for size in sizes})

    def test_triple_indirect_boundary(self):
        boundary = (12 + 128 + 128 ** 2) * 512
        rng = random.Random(73)
        self.roundtrip({"triple": rng.randbytes(boundary + 2 * 512 + 7)})

    def test_directory_crosses_inode_sectors_and_uses_indirect_blocks(self):
        self.roundtrip({f"entry-{index:03}": f"value {index}".encode() for index in range(100)})

    def test_undersized_image_never_replaces_existing_output(self):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / "existing.sfs"
            path.write_bytes(b"existing")
            with self.assertRaisesRegex(ValueError, "insufficient data space"):
                build_sfs({"large": bytes(10 * 512)}, path, 256 + 210)
            self.assertEqual(path.read_bytes(), b"existing")

    def test_metadata_must_fit(self):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / "invalid.sfs"
            with self.assertRaisesRegex(ValueError, "no room"):
                build_sfs({}, path, 256 + 16)
            self.assertFalse(path.exists())

    def test_rejects_names_kernel_cannot_read(self):
        with tempfile.TemporaryDirectory() as root:
            for name in ("", ".", "..", "a/b", "a\x00b", "é" * 32):
                with self.subTest(name=name), self.assertRaisesRegex(ValueError, "filename"):
                    build_sfs({name: b""}, Path(root) / "invalid.sfs", 4096)

    def test_inode_capacity_is_enforced(self):
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaisesRegex(ValueError, "too many"):
                build_sfs({f"f-{i}": b"" for i in range(1024)}, Path(root) / "invalid.sfs", 4096)


def verify_build(build_dir):
    """Compare every root file to its build input before starting QEMU."""
    build_dir = Path(build_dir)
    expected = {name: (build_dir / source).read_bytes() for name, source in BOOT_ELFS.items()}
    expected.update(BOOT_TEXT)
    actual = read_root((build_dir / "root.sfs").read_bytes())
    if actual != expected:
        bad = sorted(name for name in actual.keys() | expected.keys()
                     if actual.get(name) != expected.get(name))
        raise AssertionError(f"boot image differs from inputs: {', '.join(bad)}")
    print(f"Verified all {len(expected)} root files byte-for-byte")


if __name__ == "__main__":
    import sys
    if len(sys.argv) == 3 and sys.argv[1] == "--verify-build":
        verify_build(sys.argv[2])
    else:
        unittest.main()
