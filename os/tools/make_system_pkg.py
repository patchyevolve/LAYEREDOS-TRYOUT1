#!/usr/bin/env python3
"""Build a bounded OPERtur system-path archive. Does not sign or install it."""
import argparse
from io import BytesIO
import os
from pathlib import Path
import tarfile
import tempfile

from make_pkg_repo import read_package, system_plan

MAX_ARCHIVE = 128 * 1024


def create(name, version, entries):
    header = f"[package]\nname={name}\nversion={version}\nformat=system\n[files]\n"
    header += "".join(f"f{i}={dest}\n" for i, (_,dest) in enumerate(entries))
    meta = header.encode("ascii")
    _, expected = system_plan(meta)
    assert expected == {f"data/f{i}".encode("ascii") for i in range(len(entries))}
    archive = BytesIO()
    with tarfile.open(fileobj=archive,mode="w",format=tarfile.USTAR_FORMAT) as tar:
        total = 0
        def put(path, blob):
            entry=tarfile.TarInfo(path)
            entry.size=len(blob)
            entry.mode=0o644
            tar.addfile(entry,BytesIO(blob))

        put("metadata.ini",meta)
        for i,(path, _) in enumerate(entries):
            if not path.is_file() or path.is_symlink():
                raise ValueError(f"{path}: expected a regular input file, not a symlink")
            with path.open("rb") as src:
                blob=src.read(MAX_ARCHIVE-total+1)
            if not blob or len(blob)>MAX_ARCHIVE-total:
                raise ValueError("package payload is empty or above the archive budget")
            total+=len(blob)
            put(f"data/f{i}",blob)
    result=archive.getvalue()
    if len(result)>MAX_ARCHIVE:
        raise ValueError("padded archive exceeds 128 KiB")
    return result


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("name")
    p.add_argument("version")
    p.add_argument("output",type=Path,help="new .pkg output")
    p.add_argument("files",nargs="+",metavar="INPUT=/usr/PATH")
    a=p.parse_args()
    try:
        entries=[]
        for arg in a.files:
            raw,sep,dest=arg.rpartition("=")
            if not raw or not sep or not dest or any(c in dest for c in "\r\n"):
                p.error("each file requires INPUT=/usr/PATH")
            entries.append((Path(raw),dest))
        content=create(a.name,a.version,entries)
        with tempfile.TemporaryDirectory(dir=a.output.parent) as d:
            stage=Path(d)/"candidate"
            stage.write_bytes(content)
            read_package(stage)
            os.link(stage,a.output)
    except (OSError,ValueError) as err:
        p.exit(1,f"system package: {err}\n")
    print(f"Created {a.output} (unsigned; sign before publishing)")


if __name__=="__main__":
    main()
