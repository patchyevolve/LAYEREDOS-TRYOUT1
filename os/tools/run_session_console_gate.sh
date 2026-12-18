#!/usr/bin/env bash
set -euo pipefail
if [[ $# != 1 ]]; then echo "Usage: $0 NEW_OUT_DIR" >&2; exit 2; fi
mkdir -- "$1"
out=$(realpath -- "$1")
cd "$(dirname -- "$0")/.."
export TMPDIR="$out"
make -j2 rootfs build/kernel.elf build/kernel-uefi.elf \
    build/init-c.elf build/serviced-c.elf build/session-console-c.elf \
    build/console-signal-c.elf build/pipe-lifetime-c.elf
python3 -B - "$out" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0,"tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
w = Path(sys.argv[1])
k = Path("build").resolve()
sfs, iso = w/"console.sfs", w/"console-fixture.iso"
extras = {f"{n}.elf":(k/f"{n}-c.elf").read_bytes()
          for n in ("init", "serviced", "session-console", "console-signal", "pipe-lifetime")}
build_boot_sfs(k, sfs, extras)
build(k/"kernel.elf", sfs, iso, Path("boot/grub.cfg").resolve(), uefi_kernel=k/"kernel-uefi.elf")
PY
for cpu in ${OPERTUR_CONSOLE_PROFILES:-1 2}; do
    OPERTUR_CONSOLE_CPUS="$cpu" python3 -B tools/test_session_console_gate.py "$out/console-fixture.iso" "$out/vm-$cpu"
done
