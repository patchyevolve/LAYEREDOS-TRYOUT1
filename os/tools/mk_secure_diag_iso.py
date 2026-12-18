#!/usr/bin/env python3
"""Package a signed, self-contained EFI app on an El Torito/GPT image."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def run(*args):
    subprocess.run(args, check=True)


def package(efi, output, *, installer=False):
    with tempfile.TemporaryDirectory(prefix="opertur-secure-iso-", dir=output.parent) as tmp:
        d = Path(tmp)
        tree = d / "tree"
        tree.mkdir()
        (tree / "README.txt").write_text(
            "OPERtur Secure Boot NVMe installer for disposable QEMU VMs only.\n" if installer else
            "OPERtur Secure Boot diagnostics. UEFI only. No installer or disk writes.\n")
        esp = d / "esp.img"
        with esp.open("wb") as out:
            # El Torito's 16-bit sector count cannot describe a 32 MiB ESP.
            out.truncate((24 if installer else 16) * 1024 * 1024)
        run("mformat", "-i", str(esp), "-v", "OPERTURSB", "::")
        run("mmd", "-i", str(esp), "::/EFI", "::/EFI/BOOT")
        run("mcopy", "-i", str(esp), str(efi), "::/EFI/BOOT/BOOTX64.EFI")
        staged = d / "secure.iso"
        run("xorriso", "-as", "mkisofs", "-R", "-V", "OPERTUR_SB", "-o", str(staged),
            "-append_partition", "2", "0xef", str(esp), "-appended_part_as_gpt",
            "-e", "--interval:appended_partition_2:all::", "-no-emul-boot", str(tree))
        os.replace(staged, output)


def sign(efi, certificate, key, output):
    signer = shutil.which("systemd-sbsign")
    if not signer and Path("/usr/lib/systemd/systemd-sbsign").is_file():
        signer = "/usr/lib/systemd/systemd-sbsign"
    if signer:
        run(signer, "sign", str(efi), "--private-key", str(key), "--certificate",
            str(certificate), "--output", str(output))
    elif shutil.which("sbsign"):
        run("sbsign", "--key", str(key), "--cert", str(certificate), "--output", str(output), str(efi))
    else:
        raise ValueError("install systemd-sbsign or sbsign")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("efi", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--certificate", type=Path, required=True)
    p.add_argument("--key", type=Path, required=True)
    a = p.parse_args()
    try:
        with tempfile.TemporaryDirectory(prefix="opertur-sign-") as tmp:
            signed = Path(tmp) / "BOOTX64.EFI"
            sign(a.efi, a.certificate, a.key, signed)
            package(signed, a.output)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"FAIL: {exc}\n")


if __name__ == "__main__":
    main()
