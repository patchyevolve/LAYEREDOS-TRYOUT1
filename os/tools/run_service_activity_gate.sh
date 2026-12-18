#!/usr/bin/env bash
set -euo pipefail
[[ $# == 1 ]] || { echo "usage: $0 OUT_DIR" >&2; exit 2; }
mkdir -p -- "$1"
out=$(realpath -- "$1")
cd "$(dirname "$0")/.."
export TMPDIR="$out"
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/activity-gate-c.elf build/init-c.elf
python3 -B - "$out" <<'PY'
from pathlib import Path
import subprocess
import sys
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
p = Path(sys.argv[1])
work = Path("build").resolve()
for name, target in (("activity-gate", "activity"), ("init", "trace")):
    elf = p / (target + ".elf")
    subprocess.run(["strip", "--strip-debug", "-o", str(elf), str(work / (name + "-c.elf"))], check=True)
    additions = {"init.elf": elf.read_bytes(), "init.autostart": b"enabled\n"}
    if target == "trace":
        additions["init.activity"] = b"enabled\n"
    build_boot_sfs(work, p / (target + ".sfs"), additions)
    build(work / "kernel.elf", p / (target + ".sfs"), p / (target + ".iso"),
          Path("boot/grub.cfg").resolve(), uefi_kernel=work / "kernel-uefi.elf")
PY
python3 -Bu tools/test_service_activity.py "$out"
