#!/usr/bin/env python3
"""Build a bootable SFS root image using the kernel's on-disk layout."""

import os
from pathlib import Path
import struct
import tempfile

from version_info import version

# Keep these in sync with src/kernel/sfs.h and journal.h.
SFS_MAGIC = 0x53465302
SFS_BLOCK_SIZE = 512
SFS_MAX_INODES = 1024
SFS_NAME_MAX = 64
SFS_DIRECT = 12
SFS_INDIRECT_PTRS = SFS_BLOCK_SIZE // 4
SFS_TYPE_FILE = 1
SFS_TYPE_DIR = 2
SFS_INODE = struct.Struct("<HHI12I8I")
SFS_INODES_PER_BLOCK = SFS_BLOCK_SIZE // SFS_INODE.size
SFS_DIRENT = struct.Struct("<I64s")
POINTER_BLOCK = struct.Struct("<128I")
BITS_PER_BLOCK = SFS_BLOCK_SIZE * 8
# Reserve a modest bitmap in the seed to avoid relocation for small targets.
INSTALL_BITMAP_RESERVE_BYTES = 1040 * 1024 * 1024
JOURNAL_BLOCKS = 256
JOURNAL_MAGIC = 0x4A524E4C
JOURNAL_CHECKSUM_SEED = 0xDEADBEEF

BOOT_ELFS = {
    "hello.elf": "user_program.elf",
    "cat.elf": "cat_program.elf",
    "hello-c.elf": "hello-c.elf",
    "tcp_echo.elf": "tcp_echo-c.elf",
    "udp_echo.elf": "udp_echo-c.elf",
    "thread_test.elf": "thread_test-c.elf",
    "ld.so": "ld.so",
    "libdyn.so": "libdyn.so",
    "hello-dyn.elf": "hello-dyn.elf",
}
BOOT_TEXT = {
    "version.txt": f"OPERtur/TRY1 OS v{version()}\nLayered x86-64 Kernel\n".encode(),
    "welcome.txt": b"echo Welcome to OPERtur/TRY1 OS!\nversion\nls\n",
}


def ceil_div(n, d):
    return (n + d - 1) // d


def bitmap(valid_bits, storage_blocks):
    """Reserve padding bits: the kernel allocator searches complete sectors."""
    result = bytearray(b"\xff" * (storage_blocks * SFS_BLOCK_SIZE))
    full, remainder = divmod(valid_bits, 8)
    result[:full] = bytes(full)
    if remainder:
        result[full] = (0xff << remainder) & 0xff
    return result


def set_bit(buf, bit):
    buf[bit // 8] |= 1 << (bit % 8)


def build_sfs(files, out_path, total_blocks, reserve_bitmap_bits=0):
    usable = total_blocks - JOURNAL_BLOCKS
    if not 16 <= usable <= 0xffffffff:
        raise ValueError("invalid SFS image size")
    if len(files) >= SFS_MAX_INODES:
        raise ValueError("too many SFS files")

    # Inodes never cross sector boundaries; the kernel leaves sector-end padding.
    inode_bmap_start = 1
    block_bmap_start = inode_bmap_start + ceil_div(SFS_MAX_INODES, BITS_PER_BLOCK)
    reserved_bitmap = ceil_div(reserve_bitmap_bits, BITS_PER_BLOCK)
    inode_table_start = block_bmap_start + max(reserved_bitmap, ceil_div(usable, BITS_PER_BLOCK))
    data_start = inode_table_start + ceil_div(SFS_MAX_INODES, SFS_INODES_PER_BLOCK)
    if data_start >= usable:
        raise ValueError("SFS image has no room for data blocks")

    image = bytearray(total_blocks * SFS_BLOCK_SIZE)
    inode_bmap = bitmap(SFS_MAX_INODES, block_bmap_start - inode_bmap_start)
    # Bit zero is data_start, not disk sector zero.
    block_bmap = bitmap(usable - data_start, inode_table_start - block_bmap_start)
    next_sector = data_start

    def write_block(sector, data):
        start = sector * SFS_BLOCK_SIZE
        image[start:start + SFS_BLOCK_SIZE] = data.ljust(SFS_BLOCK_SIZE, b"\x00")

    def allocate_block(data):
        nonlocal next_sector
        if next_sector >= usable:
            raise ValueError("SFS image has insufficient data space")
        sector = next_sector
        next_sector += 1
        set_bit(block_bmap, sector - data_start)
        write_block(sector, data)
        return sector

    def allocate_pointer_block(pointers):
        return allocate_block(POINTER_BLOCK.pack(
            *pointers, *([0] * (SFS_INDIRECT_PTRS - len(pointers)))
        ))

    def write_inode(inum, kind, data):
        block_count = ceil_div(len(data), SFS_BLOCK_SIZE)
        if block_count > SFS_DIRECT + SFS_INDIRECT_PTRS + SFS_INDIRECT_PTRS ** 2 + SFS_INDIRECT_PTRS ** 3:
            raise ValueError("SFS file exceeds the kernel's block addressing limit")
        blocks = [
            allocate_block(data[i:i + SFS_BLOCK_SIZE])
            for i in range(0, len(data), SFS_BLOCK_SIZE)
        ]
        direct = (blocks[:SFS_DIRECT] + [0] * SFS_DIRECT)[:SFS_DIRECT]
        single_end = SFS_DIRECT + SFS_INDIRECT_PTRS
        single = blocks[SFS_DIRECT:single_end]
        double_end = single_end + SFS_INDIRECT_PTRS ** 2

        def pointer_tree(values, depth):
            if not values:
                return 0
            if depth == 1:
                return allocate_pointer_block(values)
            step = SFS_INDIRECT_PTRS ** (depth - 1)
            return allocate_pointer_block([
                pointer_tree(values[i:i + step], depth - 1)
                for i in range(0, len(values), step)
            ])

        indirect = pointer_tree(single, 1)
        double_indirect = pointer_tree(blocks[single_end:double_end], 2)
        triple_indirect = pointer_tree(blocks[double_end:], 3)

        sector, slot = divmod(inum, SFS_INODES_PER_BLOCK)
        offset = (inode_table_start + sector) * SFS_BLOCK_SIZE + slot * SFS_INODE.size
        mode = 0o644 if kind == SFS_TYPE_FILE else 0o755
        SFS_INODE.pack_into(image, offset, kind, mode, len(data), *direct,
                            indirect, double_indirect, triple_indirect, 0, 0, 0, 1, 0)
        set_bit(inode_bmap, inum)

    # Dirents, unlike inodes, are a continuous byte stream across data blocks.
    names = []
    for name in files:
        encoded = name.encode("utf-8")
        if (not encoded or len(encoded) >= SFS_NAME_MAX or "/" in name
                or "\x00" in name or name in (".", "..")):
            raise ValueError(f"invalid SFS filename: {name!r}")
        names.append(encoded)
    # Inode 0 is reserved as the root and denotes an unused directory entry.
    dirents = b"".join(
        SFS_DIRENT.pack(inum, name) for inum, name in enumerate(names, 1)
    )
    write_inode(0, SFS_TYPE_DIR, dirents)
    for inum, data in enumerate(files.values(), 1):
        write_inode(inum, SFS_TYPE_FILE, data)

    image[inode_bmap_start * SFS_BLOCK_SIZE:block_bmap_start * SFS_BLOCK_SIZE] = inode_bmap
    image[block_bmap_start * SFS_BLOCK_SIZE:inode_table_start * SFS_BLOCK_SIZE] = block_bmap

    words = (SFS_MAGIC, SFS_MAX_INODES, usable, inode_bmap_start,
             block_bmap_start, inode_table_start, data_start, 0)
    checksum = 0
    for word in words:
        checksum ^= word
    struct.pack_into("<9I", image, 0, *words, checksum)

    # Match journal_init(): sequence starts at one and the ring is empty.
    journal_offset = usable * SFS_BLOCK_SIZE
    struct.pack_into("<5I", image, journal_offset, JOURNAL_MAGIC, 1, 0, 0, 0)
    struct.pack_into("<I", image, journal_offset + SFS_BLOCK_SIZE - 4,
                     JOURNAL_CHECKSUM_SEED ^ JOURNAL_MAGIC ^ 1)

    # A failed build must not replace an existing image with a partial one.
    out_path = Path(out_path)
    staged = None
    try:
        with tempfile.NamedTemporaryFile(dir=out_path.parent, delete=False) as output:
            staged = Path(output.name)
            output.write(image)
        os.replace(staged, out_path)
    finally:
        if staged is not None:
            staged.unlink(missing_ok=True)
    print(f"  SFS image: {out_path} ({total_blocks} blocks, {len(files)} files, {usable} usable)")


def build_boot_sfs(build_dir, output, extra_files=None, *, total_blocks=4096):
    files = {name: (build_dir / elf).read_bytes() for name, elf in BOOT_ELFS.items()}
    files.update(BOOT_TEXT)
    if extra_files:
        files.update(extra_files)
    build_sfs(files, output, total_blocks, INSTALL_BITMAP_RESERVE_BYTES // SFS_BLOCK_SIZE)


def main():
    build_dir = Path(__file__).resolve().parent.parent / "build"
    try:
        build_boot_sfs(build_dir, build_dir / "root.sfs")
    except (OSError, ValueError) as exc:
        raise SystemExit(f"mksfs: {exc}") from exc


if __name__ == "__main__":
    main()
