#!/usr/bin/env bash
set -euo pipefail
[[ $# = 1 ]] || { echo "usage: $0 NEW_OUTPUT_DIRECTORY" >&2; exit 2; }
mkdir -- "$1"
out=$(realpath -- "$1")
cd "$(dirname "$0")/.."
export TMPDIR="$out"
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/init-c.elf \
    build/serviced-c.elf build/session-console-c.elf build/init-power-fixture-c.elf
python3 -B - "$out" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
out = Path(sys.argv[1])
k = Path("build").resolve()
extra = {
    "init.autostart": b"enabled\n",
    "init.default": b"# Empty safe fallback; local config is /etc/init.conf.\n",
    "fixture.conf": (
        b"alpha /power-fixture.elf - 0 notify env:ROLE=alpha\n"
        b"beta /power-fixture.elf alpha 1 notify env:ROLE=beta\n"
        b"gamma /power-fixture.elf beta 0 notify env:ROLE=gamma\n"
    ),
}
for name, target in (("init", "init"), ("serviced", "serviced"),
                     ("session-console", "session-console"),
                     ("init-power-fixture", "power-fixture")):
    extra[target + ".elf"] = (k/(name+"-c.elf")).read_bytes()
build_boot_sfs(k, out/"fixture.sfs", extra, total_blocks=8192)
build(k/"kernel.elf", out/"fixture.sfs", out/"fixture.iso", Path("boot/grub.cfg").resolve(),
      uefi_kernel=k/"kernel-uefi.elf")
PY
python3 -Bu tools/test_init_power.py "$out/fixture.iso" "$out/guests"
