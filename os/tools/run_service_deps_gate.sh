#!/usr/bin/env bash
set -euo pipefail
usage() { echo "Usage: $0 NEW_OUTPUT_DIRECTORY | --direct [--cpus 1|16]" >&2; exit 2; }
direct=0
if [[ ${1:-} == --direct ]]; then
    direct=1
    shift
    cpu=1
    if [[ $# == 2 && $1 == --cpus && ( $2 == 1 || $2 == 16 ) ]]; then
        cpu=$2
    elif [[ $# != 0 ]]; then
        usage
    fi
    command -v -- "${QEMU:-qemu-system-x86_64}" >/dev/null ||
        { echo "QEMU executable not found: ${QEMU:-qemu-system-x86_64}" >&2; exit 127; }
    cache="${XDG_CACHE_HOME:-$HOME/.cache}/opertur"
    mkdir -p -- "$cache"
    out=$(mktemp -d "$cache/service-smoke.XXXXXX")
    printf 'Service smoke logs: %s\n' "$out"
else
    [[ $# == 1 && $1 != -* ]] || usage
    mkdir -- "$1"
    out=$(realpath -- "$1")
fi
cd "$(dirname "$0")/.."
export TMPDIR="$out"
targets=(build/kernel.elf build/init-c.elf build/serviced-c.elf build/service-deps-fixture-c.elf)
if (( direct == 0 )); then targets+=(rootfs build/kernel-uefi.elf); fi
make -j2 "${targets[@]}"
python3 -B - "$out" "$direct" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
out = Path(sys.argv[1])
k = Path("build").resolve()
extra = {
    "init.autostart": b"enabled\n",
    "init.default": (
        b"alpha /deps-fixture.elf - 1 notify env:ROLE=alpha"
        + (b" health:1800" if __import__("os").getenv("OPERTUR_DEPS_HEALTH") == "1" else b"")
        + b"\n"
        b"beta /deps-fixture.elf alpha 0 notify env:ROLE=beta\n"
        b"gamma /deps-fixture.elf beta,independent 0 notify env:ROLE=gamma\n"
        b"independent /deps-fixture.elf - 0 notify env:ROLE=independent\n"
    ),
}
for name, target in (("init", "init"), ("serviced", "serviced"),
                     ("service-deps-fixture", "deps-fixture")):
    extra[target + ".elf"] = (k/(name+"-c.elf")).read_bytes()
build_boot_sfs(k, out/"fixture.sfs", extra, total_blocks=8192)
if sys.argv[2] == "0":
    build(k/"kernel.elf", out/"fixture.sfs", out/"fixture.iso", Path("boot/grub.cfg").resolve(),
          uefi_kernel=k/"kernel-uefi.elf")
PY
if (( direct )); then
    OPERTUR_DEPS_PROFILES="$cpu" python3 -Bu tools/test_service_deps.py \
        "$out/fixture.sfs" "$out/guests" --kernel build/kernel.elf
else
    python3 -Bu tools/test_service_deps.py "$out/fixture.iso" "$out/guests"
fi
