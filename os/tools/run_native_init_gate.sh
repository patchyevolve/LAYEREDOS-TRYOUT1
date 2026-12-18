#!/usr/bin/env bash
set -eu
if [ "$#" -ne 1 ]; then echo "Usage: $0 OUT_DIR" >&2; exit 2; fi
mkdir -p -- "$1"
out=$(realpath -- "$1")
cd "$(dirname -- "$0")/.."
export TMPDIR="$out"
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/init-c.elf build/serviced-c.elf build/init-orphan-c.elf build/init-observe-c.elf build/init-retry-c.elf build/svc-good-c.elf build/svc-env-c.elf build/svc-term-a-c.elf
python3 -B - "$out" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
out = Path(sys.argv[1])
k = Path("build").resolve()
names = ("init", "serviced", "init-orphan", "init-observe", "init-retry", "svc-good", "svc-env", "svc-term-a")
extras = {f"{n}.elf": (k/f"{n}-c.elf").read_bytes() for n in names}
extras["init-fixture.conf"] = b"setup /svc-env.elf - 0 env:PROFILE=development=local env:EMPTY=\nretry /init-retry.elf setup 1 background\nworker /svc-term-a.elf setup 0 background\n"
extras["init-invalid.conf"] = b"a /svc-good.elf b 0\nb /svc-good.elf a 0\n"
build_boot_sfs(k, out/"fixture.sfs", extras)
build(k/"kernel.elf", out/"fixture.sfs", out/"fixture.iso", Path("boot/grub.cfg").resolve(),
      uefi_kernel=k/"kernel-uefi.elf")
PY
python3 -B tools/test_native_init.py --iso "$out/fixture.iso" --logs "$out/vm"
