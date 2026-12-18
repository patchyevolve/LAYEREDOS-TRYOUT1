#!/usr/bin/env python3
"""Copy an offline virtual disk, replacing only its OPERtur EFI boot file."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ESP = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
BOOT = "::/EFI/BOOT/BOOTX64.EFI"


def file_image(path):
    if not path.is_file() or path.is_symlink():
        raise ValueError(f"{path}: expected a regular offline raw image, never a block device")
    return path.resolve()


def bounds(path):
    table = json.loads(subprocess.check_output(["sfdisk", "--json", str(path)]))["partitiontable"]
    if table.get("label") != "gpt" or table.get("sectorsize") != 512:
        raise ValueError(f"{path}: expected an OPERtur GPT image with 512-byte sectors")
    parts = [p for p in table["partitions"]
             if p["type"].lower() == ESP and p.get("name") == "OPERtur-EFI"]
    if len(parts) != 1:
        raise ValueError(f"{path}: expected one OPERtur-EFI partition")
    start, end = 512 * parts[0]["start"], 512 * (parts[0]["start"] + parts[0]["size"])
    if not 0 < start < end <= path.stat().st_size:
        raise ValueError("invalid partition range")
    return start, end


def outside_digest(path, start, end):
    h = hashlib.sha256()
    with path.open("rb") as f:
        left = start
        while left:
            chunk = f.read(min(left, 1024 * 1024))
            if not chunk:
                raise ValueError("unexpected end of source image")
            left -= len(chunk)
            h.update(chunk)
        f.seek(end)
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def upgrade(source, iso, output):
    source, iso = file_image(source), file_image(iso)
    if output.exists() or output.is_symlink():
        raise ValueError("output already exists; choose a new filename")
    start, end = bounds(source)
    with tempfile.TemporaryDirectory(prefix="opertur-esp-", dir=output.parent) as tmp:
        d = Path(tmp)
        payload, efi, staged = d / "payload.raw", d / "boot.efi", d / "updated.raw"
        subprocess.run(["xorriso", "-osirrox", "on", "-indev", str(iso),
                        "-extract", "/boot/install-uefi.img", str(payload)], check=True)
        fresh_start, _ = bounds(payload)
        subprocess.run(["mcopy", "-i", f"{payload}@@{fresh_start}", BOOT, str(efi)], check=True)
        original_hash = outside_digest(source, start, end)
        shutil.copyfile(source, staged)
        subprocess.run(["mcopy", "-o", "-i", f"{staged}@@{start}", str(efi), BOOT], check=True)
        subprocess.run(["sfdisk", "--verify", str(staged)], check=True)
        if staged.stat().st_size != source.stat().st_size or bounds(staged) != (start, end):
            raise ValueError("partition layout or disk size changed")
        if outside_digest(staged, start, end) != original_hash:
            raise ValueError("bytes outside the EFI partition changed")
        os.chmod(staged, source.stat().st_mode & 0o777)
        # Publish without overwriting any path another process created.
        os.link(staged, output)
    print(f"Updated copy: {output}; GPT and all non-EFI bytes match the source")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("source", type=Path)
    p.add_argument("iso", type=Path)
    p.add_argument("output", type=Path)
    a = p.parse_args()
    try:
        upgrade(a.source, a.iso, a.output)
    except (OSError, ValueError, subprocess.CalledProcessError, KeyError) as exc:
        p.exit(1, f"FAIL: {exc}\n")


if __name__ == "__main__":
    main()
