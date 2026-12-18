#!/usr/bin/env bash
set -eu
if [ "$#" -ne 2 ]; then echo "Usage: $0 OUT_DIR SOURCE_COMMIT" >&2; exit 2; fi
case "$2" in (*[!0123456789abcdef]*|"") echo "Invalid source commit" >&2; exit 2;; esac
mkdir -p -- "$1"
out=$(realpath -- "$1")
src_commit=$2
cd "$(dirname -- "$0")/.."
export TMPDIR="$out"
iso="$out/opertur-stage8-dev-$src_commit.iso"
test ! -e "$iso" || { echo "Refusing to replace an existing development image" >&2; exit 2; }
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/pkg-c.elf build/serviced-c.elf build/init-c.elf build/session-console-c.elf
python3 -B - "$iso" "$src_commit" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
iso, commit = Path(sys.argv[1]), sys.argv[2]
k = Path("build").resolve()
root = iso.with_suffix(".sfs")
extras = {"pkg.elf": (k/"pkg-c.elf").read_bytes(),
          "serviced.elf": (k/"serviced-c.elf").read_bytes(),
          "init.elf": (k/"init-c.elf").read_bytes(),
          "session-console.elf": (k/"session-console-c.elf").read_bytes(),
          "stage8-build.txt": f"OPERtur Stage 8 development build {commit}\n".encode()}
build_boot_sfs(k, root, extras)
build(k/"kernel.elf", root, iso, Path("boot/grub.cfg").resolve(), uefi_kernel=k/"kernel-uefi.elf")
PY
(cd "$out" && sha256sum "$(basename -- "$iso")" > "$(basename -- "$iso").sha256")
