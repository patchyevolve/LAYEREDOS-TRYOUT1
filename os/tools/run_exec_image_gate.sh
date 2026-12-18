#!/usr/bin/env bash
set -eu
if [ "$#" -ne 1 ]; then echo "Usage: $0 OUT_DIR" >&2; exit 2; fi
mkdir -p -- "$1"
out=$(realpath -- "$1")
cd "$(dirname -- "$0")/.."
export TMPDIR="$out"
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/exec-image-c.elf build/exec-child-c.elf build/boot/exec-child-c.o
ld -nostdlib -pie -dynamic-linker /ld.so -z max-page-size=0x1000 -o "$out/exec-dyn.elf" build/lib/libuser/crt0.o build/boot/exec-child-c.o -L build/lib/ldso -ldyn -L build/libuser -lc
python3 -B - "$out" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0,"tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
dst=Path(sys.argv[1])
k=Path("build").resolve()
build_boot_sfs(k,dst/"fixture.sfs",{"exec-image.elf":(k/"exec-image-c.elf").read_bytes(), "exec-child.elf":(k/"exec-child-c.elf").read_bytes(), "exec-dyn.elf":(dst/"exec-dyn.elf").read_bytes(), "bad-native":b"not an ELF file"})
build(k/"kernel.elf",dst/"fixture.sfs",dst/"fixture.iso",Path("boot/grub.cfg").resolve(),uefi_kernel=k/"kernel-uefi.elf")
PY
python3 -B tools/test_exec_image.py --iso "$out/fixture.iso" --logs "$out/vm"
