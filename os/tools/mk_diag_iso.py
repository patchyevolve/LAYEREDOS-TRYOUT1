#!/usr/bin/env python3
"""Build the EFI-only diagnostics image, with no installer or disk payload."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def build(kernel, output, config):
    rescue = shutil.which("grub2-mkrescue") or shutil.which("grub-mkrescue")
    efi = Path("/usr/lib/grub/x86_64-efi")
    if not rescue or not shutil.which("xorriso") or not (efi / "multiboot2.mod").is_file():
        raise ValueError("install x86_64 EFI GRUB modules, grub-mkrescue and xorriso")
    with tempfile.TemporaryDirectory(prefix="opertur-diag-", dir=output.parent) as temp:
        temp = Path(temp)
        tree = temp / "tree"
        (tree / "boot" / "grub").mkdir(parents=True)
        shutil.copyfile(kernel, tree / "boot" / "kernel.elf")
        shutil.copyfile(config, tree / "boot" / "grub" / "grub.cfg")
        out = temp / "live.iso"
        subprocess.run([rescue, "-d", str(efi), "-o", str(out), str(tree)], check=True)
        os.replace(out, output)


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit("usage: mk_diag_iso.py KERNEL OUTPUT_ISO GRUB_CFG")
    try:
        build(*(Path(a) for a in sys.argv[1:]))
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f"mk_diag_iso: {exc}") from exc
