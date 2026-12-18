#!/usr/bin/env python3
"""Sign both native UEFI boot paths, then package the QEMU-only NVMe installer."""
import argparse
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory

from mk_secure_diag_iso import package, sign
from mk_uefi_disk import build_uefi_disk


def sparse_template(disk, output):
    page = 4096
    blank = bytes(page)
    data = disk.read_bytes()
    if len(data) != 64 * 1024 * 1024:
        raise ValueError("unexpected disk template size")
    with output.open("wb") as fp:
        for offset in range(0, len(data), page):
            block = data[offset:offset+page]
            if block != blank:
                fp.write(struct.pack("<II", offset, page))
                fp.write(block)


def native_loader(kernel, output, mode, *, disk=None, cc="clang", ld="ld"):
    d = output.parent
    source, asm, obj = (d / (output.stem + suffix) for suffix in (".S", ".obj", "-loader.obj"))
    symbols = subprocess.check_output(["nm", str(kernel)], text=True)
    addr, = (line.split()[0] for line in symbols.splitlines() if line.endswith(" T opertur_efi_entry"))
    asm_text = '.section .rdata,"dr"\n.globl payload_begin,payload_end\n'
    asm_text += f'payload_begin:\n.incbin "{kernel}"\npayload_end:\n'
    if disk is not None:
        asm_text += f'.globl disk_begin,disk_end\ndisk_begin:\n.incbin "{disk}"\ndisk_end:\n'
    source.write_text(asm_text)
    target = [cc, "-target", "x86_64-w64-windows-gnu"]
    subprocess.run([*target, "-c", source, "-o", asm], check=True)
    subprocess.run([*target, "-Os", "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
                    "-mno-red-zone", "-fshort-wchar", "-Wall", "-Wextra", "-Werror",
                    f"-DEFI_{mode}", f"-DEFI_BRIDGE=0x{addr}ULL", "-c",
                    "src/efi/diag_efi.c", "-o", obj], check=True)
    subprocess.run([ld, "-mi386pep", "--subsystem", "10", "--enable-reloc-section",
                    "--image-base", "0", "-e", "efi_main", "-o", output, obj, asm], check=True)


def selector(output, *, cc="clang", ld="ld"):
    obj = output.with_suffix(".obj")
    subprocess.run([cc, "-target", "x86_64-w64-windows-gnu", "-Os", "-ffreestanding",
                    "-fno-builtin", "-fno-stack-protector", "-mno-red-zone",
                    "-fshort-wchar", "-Wall", "-Wextra", "-Werror", "-I", "src/include",
                    "-c", "src/efi/update_efi.c", "-o", obj], check=True)
    subprocess.run([ld, "-mi386pep", "--subsystem", "10", "--enable-reloc-section",
                    "--image-base", "0", "-e", "efi_main", "-o", output, obj],check=True)


def build(kernel, rootfs, output, cert, key, *, cc="clang", ld="ld", efi_copy=None, updates=False, slot_output=None):
    kernel, output = kernel.resolve(), output.resolve()
    with TemporaryDirectory(prefix="secure-install-", dir=output.parent) as work:
        d = Path(work)
        native_loader(kernel, d / "disk.efi", "DISK", cc=cc, ld=ld)
        sign(d / "disk.efi", cert, key, d / "signed-disk.efi")
        signed = d / "signed-disk.efi"
        if slot_output is not None:
            slot_output.write_bytes(signed.read_bytes())
        if updates:
            selector(d / "selector.efi", cc=cc, ld=ld)
            boot = d / "signed-selector.efi"
            sign(d / "selector.efi", cert, key, boot)
            build_uefi_disk(None, rootfs, d / "disk.raw", None, signed_efi=boot, slot_payload=signed)
        else:
            build_uefi_disk(None, rootfs, d / "disk.raw", None, signed_efi=d / "signed-disk.efi")
        sparse_template(d / "disk.raw", d / "disk.sparse")
        native_loader(kernel, d / "install.efi", "INSTALL", disk=d / "disk.sparse", cc=cc, ld=ld)
        sign(d / "install.efi", cert, key, d / "signed-install.efi")
        package(d / "signed-install.efi", output, installer=True)
        if efi_copy is not None:
            efi_copy.write_bytes((d / "signed-install.efi").read_bytes())


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("kernel", "rootfs", "output", "cert", "key"):
        p.add_argument("--" + name, required=True, type=Path)
    p.add_argument("--cc", default="clang")
    p.add_argument("--ld", default="ld")
    p.add_argument("--updates",action="store_true",help="install the A/B boot layout")
    p.add_argument("--slot-output",type=Path,help="also emit the signed update EFI payload")
    a = p.parse_args()
    build(a.kernel, a.rootfs, a.output, a.cert, a.key, cc=a.cc, ld=a.ld, updates=a.updates, slot_output=a.slot_output)


if __name__ == "__main__":
    main()
