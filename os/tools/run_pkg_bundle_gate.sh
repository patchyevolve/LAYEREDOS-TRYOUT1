#!/usr/bin/env bash
set -euo pipefail
[[ $# == 1 ]] || { echo "usage: $0 OUT_DIR" >&2; exit 2; }
mkdir -p -- "$1"
out=$(realpath -- "$1")
cd "$(dirname "$0")/.."
export TMPDIR="$out"
make -W src/boot/pkg-bundle-cut-c.c -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/pkg-c.elf build/pkg-bundle-cut-c.elf
python3 -B - "$out" <<'PY'
from pathlib import Path
import hashlib
import io
import json
import subprocess
import sys
import tarfile

sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
p = Path(sys.argv[1])
work = Path("build").resolve()
def bundle(files):
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for name, body in [("metadata.ini", b"[package]\nname=sample\nversion=2.0\nformat=bundle\n"), *files]:
            entry = tarfile.TarInfo(name)
            entry.size = len(body)
            tar.addfile(entry, io.BytesIO(body))
    return stream.getvalue()

a = b"CONFIG-MEMBER-EXACT\n"
b = b"SECOND-MEMBER-EXACT\n"
archives = {
    "bundle.pkg": bundle([("data/config", a), ("data/readme", b)]),
    "dub.pkg": bundle([("data/config", a), ("data/config", b)]),
    "out.pkg": bundle([("data/config", a), ("data/../outside", b)]),
    "other.pkg": bundle([("data/config", a), ("data/readme", b + b"other")]),
}
(p / "pins.json").write_text(json.dumps({name: hashlib.sha256(blob).hexdigest() for name, blob in archives.items()}))
extra = dict(archives)
for source, target in (("pkg", "pkg"), ("pkg-bundle-cut", "pkg-cut")):
    elf = p / (target + ".elf")
    subprocess.run(["strip", "--strip-debug", "-o", str(elf), str(work / (source + "-c.elf"))], check=True)
    extra[target + ".elf"] = elf.read_bytes()
build_boot_sfs(work, p / "fixture.sfs", extra)
build(work / "kernel.elf", p / "fixture.sfs", p / "fixture.iso", Path("boot/grub.cfg").resolve(),
      uefi_kernel=work / "kernel-uefi.elf")
PY
python3 -Bu tools/test_pkg_bundle.py "$out"
