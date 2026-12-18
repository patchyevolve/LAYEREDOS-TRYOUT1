#!/usr/bin/env bash
set -eu
if [ "$#" -ne 1 ]; then echo "Usage: $0 OUT_DIR" >&2; exit 2; fi
mkdir -p -- "$1"
out=$(realpath -- "$1")
cd "$(dirname -- "$0")/.."
export TMPDIR="$out"
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/pkg-c.elf
python3 -B - "$out" <<'PY'
from hashlib import sha256
from io import BytesIO
from pathlib import Path
import json, sys, tarfile
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
out = Path(sys.argv[1])
k = Path("build").resolve()
normal = [("metadata.ini", b"[package]\nname=demo\nversion=1.0\n"), ("data/payload", b"hello package\n")]
def pack(files):
    blob = BytesIO()
    with tarfile.open(fileobj=blob, mode="w", format=tarfile.USTAR_FORMAT) as t:
        for path, content in files:
            entry = tarfile.TarInfo(path)
            entry.size = len(content)
            t.addfile(entry, BytesIO(content))
    return blob.getvalue()
archives = {"demo.pkg": pack(normal), "extra.pkg": pack(normal + [("extra.txt", b"extra")]),
            "order.pkg": pack(list(reversed(normal)))}
archives["second.pkg"] = pack([normal[0], ("data/payload", b"alternate payload\n")])
recovery_payload = b"recovery payload\n"
archives["recovery.pkg"] = pack([("metadata.ini", b"[package]\nname=recovery\nversion=2.0\n"),
                                  ("data/payload", recovery_payload)])
archives["wrong.pkg"] = pack([("metadata.ini", b"[package]\nname=recovery\nversion=2.0\n"),
                               ("data/payload", b"different bytes!\n")])
archives["short.pkg"] = archives["demo.pkg"][:1536]
archives["large.pkg"] = bytes(128 * 1024 + 1)
(out/"pins.json").write_text(json.dumps({name: sha256(b).hexdigest() for name, b in archives.items()}))
recovery_receipt = (b"[installed]\nname=recovery\nversion=2.0\npayload-sha256=" +
                    sha256(recovery_payload).hexdigest().encode() + b"\n")
build_boot_sfs(k,out/"fixture.sfs",{**archives, "pkg.elf": (k/"pkg-c.elf").read_bytes(),
               "recovery-data": recovery_payload, "recovery-receipt": recovery_receipt})
build(k/"kernel.elf",out/"fixture.sfs",out/"fixture.iso",Path("boot/grub.cfg").resolve(),uefi_kernel=k/"kernel-uefi.elf")
PY
python3 -B tools/test_pkg_gate.py --iso "$out/fixture.iso" --logs "$out/vm" --pins "$out/pins.json"
