#!/usr/bin/env python3
"""Create a bounded OPERtur native command archive (sign separately before serving)."""
import argparse
from io import BytesIO
from pathlib import Path
import re
import struct
import tarfile

MAX = 128 * 1024


def make(name, version, binary, kind='command', requires=()):
    if not re.fullmatch(r"[a-z0-9][a-z0-9-]{0,31}", name) or not re.fullmatch(
            r"[a-z0-9][a-z0-9.-]{0,23}", version):
        raise ValueError("invalid package name or version")
    if (not 64 <= len(binary) <= MAX or binary[:7] != b"\x7fELF\x02\x01\x01"
            or struct.unpack_from("<HH", binary, 16) not in ((2, 62), (3, 62))):
        raise ValueError("expected an OPERtur x86-64 ELF, not a host executable or script")
    if kind not in ("command", "app", "library") or len(requires) > 4 or (
            kind == "app" and not requires) or (kind == "command" and requires):
        raise ValueError("invalid package kind or dependency count")
    if len({dep for dep, _ in requires}) != len(requires):
        raise ValueError("duplicate dependency")
    meta = f"[package]\nname={name}\nversion={version}\nformat={kind}\n"
    for dep, ver in sorted(requires):
        if not re.fullmatch(r"[a-z0-9][a-z0-9-]{0,31}", dep) or not re.fullmatch(
                r"[a-z0-9][a-z0-9.-]{0,23}", ver):
            raise ValueError("invalid dependency name or version")
        meta += f"require={dep}\nversion={ver}\n"
    meta = meta.encode("ascii")
    out = BytesIO()
    with tarfile.open(fileobj=out, mode="w", format=tarfile.USTAR_FORMAT) as archive:
        for path, data in (("metadata.ini", meta), ("data/payload", binary)):
            info = tarfile.TarInfo(path)
            info.size = len(data)
            archive.addfile(info, BytesIO(data))
    result = out.getvalue()
    if len(result) > MAX:
        raise ValueError("archive exceeds the supported 128 KiB package limit")
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("name")
    p.add_argument("version")
    p.add_argument("elf", type=Path)
    p.add_argument("out", type=Path)
    p.add_argument("--kind", choices=("command", "app", "library"), default="command")
    p.add_argument("--requires", action="append", default=[], metavar="NAME=VERSION")
    a = p.parse_args()
    try:
        with a.elf.open("rb") as f:
            archive = make(a.name, a.version, f.read(MAX + 1), a.kind,
                           [value.split("=", 1) for value in a.requires])
        with a.out.open("xb") as f:
            f.write(archive)
    except (ValueError, OSError) as e:
        p.exit(1, f"native command: {e}\n")


if __name__ == "__main__":
    main()
