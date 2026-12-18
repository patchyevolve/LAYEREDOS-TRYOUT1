#!/usr/bin/env bash
set -eu
if [ "$#" -ne 2 ]; then echo "Usage: $0 OUT_DIR 1|2" >&2; exit 2; fi
mkdir -p -- "$1"
out=$(realpath -- "$1")
cd "$(dirname -- "$0")/.."
export TMPDIR="$out"
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/pkg-c.elf build/serviced-c.elf build/init-c.elf build/nvme-integrity-c.elf
python3 -B - "$out" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
out = Path(sys.argv[1])
k = Path("build").resolve()
extras = {name + ".elf": (k / (name + "-c.elf")).read_bytes()
          for name in ("pkg", "serviced", "init", "nvme-integrity")}
extras["stage8-build.txt"] = b"OPERtur Stage 8 development build (NVMe integrity fixture)\n"
build_boot_sfs(k, out/"fixture.sfs", extras)
build(k/"kernel.elf", out/"fixture.sfs", out/"fixture.iso", Path("boot/grub.cfg").resolve(),
      uefi_kernel=k/"kernel-uefi.elf")
PY
python3 -B tools/test_stage8_profile.py --iso "$out/fixture.iso" --logs "$out/vm" --cpus "$2" --integrity
