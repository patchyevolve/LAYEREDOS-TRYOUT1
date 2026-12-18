#!/usr/bin/env bash
set -euo pipefail
[[ $# == 1 ]] || { echo "usage: $0 OUT_DIR" >&2; exit 2; }
mkdir -p -- "$1"
out=$(realpath -- "$1")
cd "$(dirname "$0")/.."
export TMPDIR="$out"
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/serviced-c.elf build/svc-lifecycle-c.elf build/smp-handoff-c.elf
python3 -B - "$out" <<'PY'
from pathlib import Path
import subprocess
import sys
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
p = Path(sys.argv[1])
work = Path("build").resolve()
extras = {
    "services.conf": b"hung /life.elf - 1 background\n",
    "services.autostart": b"enabled\n",
    "services.log": b"",
}
for source, target in [("serviced", "serviced"), ("svc-lifecycle", "life"), ("smp-handoff", "handoff")]:
    elf = p / (target + ".elf")
    subprocess.run(["strip", "--strip-debug", "-o", str(elf), str(work / (source + "-c.elf"))], check=True)
    extras[target + ".elf"] = elf.read_bytes()
build_boot_sfs(work, p / "fixture.sfs", extras)
build(work / "kernel.elf", p / "fixture.sfs", p / "fixture.iso",
      Path("boot/grub.cfg").resolve(), uefi_kernel=work / "kernel-uefi.elf")
PY
python3 -Bu tools/test_service_lifecycle.py "$out/fixture.iso" "$out/guests"
