#!/usr/bin/env python3
"""Test legacy ownership compatibility and an opt-in v3 Secure Boot install."""
import argparse
from pathlib import Path
import shutil
import struct
import subprocess

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import build as build_iso, native_loader
from mksfs import SFS_DIRENT, SFS_INODE, SFS_INODES_PER_BLOCK, SFS_MAGIC, SFS_MAGIC_OWNERS, build_boot_sfs
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM

SECTOR = 512


def test(out):
    out.mkdir()
    key, cert, seed = (out / n for n in ("vm.key", "vm.pem", "vars.json"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "1", "-sha256", "-subj", "/CN=OPERtur SFS ownership fixture/",
                    "-keyout", str(key), "-out", str(cert)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    store_with_test_certificate(OVMF / "vars.secboot.json", subprocess.check_output(
        ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)
    build = Path("build").resolve()
    kernel = build / "kernel-uefi.elf"

    def filesystem(name, magic):
        program = (build / "sfs-owner-probe-c.elf").read_bytes()
        files = {"ownership-check": b"A", "sfs-owner-probe.elf": program}
        directories = None
        if magic == SFS_MAGIC_OWNERS:
            files.update({"owner-a.elf": program, "owner-b.elf": program})
            directories = {"home/alice": (1001, 1002, 0o700)}
            files["home/alice/welcome.txt"] = b"welcome\n"
        path = out / name
        build_boot_sfs(build, path, files, format_magic=magic, directories=directories)
        # Seed fixture metadata only; the production builder never does this.
        with path.open("r+b") as f:
            header = f.read(SECTOR)
            assert struct.unpack_from("<I", header)[0] == magic
            table = struct.unpack_from("<I", header, 20)[0]
            root_inode = struct.unpack_from("<I", header, 28)[0]
            sector, slot = divmod(root_inode, SFS_INODES_PER_BLOCK)
            f.seek((table + sector) * SECTOR + slot * SFS_INODE.size)
            root = SFS_INODE.unpack(f.read(SFS_INODE.size))
            assert root[2] <= 12 * SECTOR
            names = bytearray()
            for block in root[3:15]:
                if block:
                    f.seek(block * SECTOR)
                    names.extend(f.read(SECTOR))
            index = {name.rstrip(b"\0").decode(): inum
                     for inum, name in SFS_DIRENT.iter_unpack(names[:root[2]])}

            def ownership(name, uid, gid, mode=None):
                idx = index[name]
                sector, slot = divmod(idx, SFS_INODES_PER_BLOCK)
                base = (table + sector) * SECTOR
                f.seek(base + SFS_INODES_PER_BLOCK * SFS_INODE.size + slot * 8)
                f.write(struct.pack("<II", uid, gid))
                if mode is not None:
                    f.seek(base + slot * SFS_INODE.size + 2)
                    f.write(struct.pack("<H", mode))

            ownership("ownership-check", 1001, 1002)
            if magic == SFS_MAGIC_OWNERS:
                ownership("owner-a.elf", 1001, 0, 0o4755)
                ownership("owner-b.elf", 2001, 0, 0o4755)
        return path

    v2, v3 = filesystem("legacy.sfs", SFS_MAGIC), filesystem("owners.sfs", SFS_MAGIC_OWNERS)
    old, new, iso = out / "legacy.raw", out / "owners.raw", out / "owners.iso"
    try:
        unsigned, signed = out / "unsigned.efi", out / "signed.efi"
        native_loader(kernel, unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        build_iso(kernel, v3, iso, cert, key)
        mk_uefi_disk.DISK_BYTES = 96 * 1024**2
        mk_uefi_disk.build_uefi_disk(None, v2, old, None, signed_efi=signed)
    finally:
        key.unlink()
    with new.open("xb") as f:
        f.truncate(96 * 1024**2)

    def start(label, disk, cpus, media=None):
        var = out / (label + ".json")
        shutil.copyfile(seed, var)
        return VM((out / (label + ".log")).open("xb"), disk, var, cpus, media)

    def probe(label, disk, cpus, argv):
        with start(label, disk, cpus) as vm, vm.log:
            vm.wait_for(SECURE, 120)
            vm.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
            vm.wait_for(b"OS> ", 90)
            vm.send(b"run /sfs-owner-probe.elf " + argv + b"\r")
            log = vm.wait_for(b"OS> ", 45)
            assert b"SFS OWNER PROBE PASS" in log, log[-1400:]
            vm.send(b"poweroff\r")
            vm.wait_for(b"System poweroff.", 55)
            assert vm.process.wait(timeout=15) == 0

    probe("legacy-boot", old, 1, b"legacy")
    print("PASS v2 boot ignores the reserved sector tail", flush=True)
    with start("install", new, 1, iso) as vm, vm.log:
        vm.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
        vm.send(b"INSTALL UEFI nvme0\r")
        vm.wait_for(b"Installation complete.", 160)
    probe("owners-first", new, 16, b"append")
    probe("owners-cold", new, 16, b"cold")
    print("PASS v3 installer, ownership, non-owner denial and data survive a Secure Boot cold boot", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    test(parser.parse_args().out.resolve())
