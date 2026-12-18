#!/usr/bin/env bash
set -eu
if [ "$#" -ne 1 ]; then echo "Usage: $0 OUT_DIR" >&2; exit 2; fi
mkdir -p -- "$1"
out=$(realpath -- "$1")
cd "$(dirname -- "$0")/.."
export TMPDIR="$out"
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/service-net-c.elf build/tcp-close-c.elf
python3 -B - "$out" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0,"tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
dst=Path(sys.argv[1])
k=Path("build").resolve()
build_boot_sfs(k,dst/"fixture.sfs",{"service-net.elf":(k/"service-net-c.elf").read_bytes(),"tcp-close.elf":(k/"tcp-close-c.elf").read_bytes()})
build(k/"kernel.elf",dst/"fixture.sfs",dst/"fixture.iso",Path("boot/grub.cfg").resolve(),uefi_kernel=k/"kernel-uefi.elf")
PY
python3 -B tools/test_service_net.py --iso "$out/fixture.iso" --logs "$out/vm"
