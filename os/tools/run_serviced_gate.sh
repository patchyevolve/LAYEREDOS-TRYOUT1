#!/usr/bin/env bash
set -eu
if [ "$#" -eq 1 ]; then
  harness=test_serviced.py
elif [ "$#" -eq 2 ] && [ "$2" = "--autostart" ]; then
  harness=test_serviced_autostart.py
else
  echo "Usage: $0 OUT_DIR [--autostart]" >&2
  exit 2
fi
mkdir -p -- "$1"
out=$(realpath -- "$1")
cd "$(dirname -- "$0")/.."
export TMPDIR="$out"
make -j4 rootfs build/kernel.elf build/kernel-uefi.elf build/serviced-c.elf build/svc-good-c.elf build/svc-env-c.elf build/svc-fail-c.elf build/svc-wait-c.elf build/svc-slow-c.elf build/svc-release-c.elf build/svc-term-a-c.elf build/svc-term-b-c.elf build/svc-stop-request-c.elf build/svc-ready-c.elf build/svc-after-ready-c.elf build/svc-noready-c.elf
python3 -B - "$out" <<'PY'
from pathlib import Path
import sys
import subprocess
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
out = Path(sys.argv[1])
k = Path("build").resolve()
extras = {n + ".elf": (k / (n + "-c.elf")).read_bytes() for n in ("serviced", "svc-good", "svc-env", "svc-fail", "svc-wait", "svc-slow", "svc-release", "svc-term-a", "svc-term-b", "svc-stop-request", "svc-ready", "svc-after-ready", "svc-noready")}
# Strip debug sections in guest fixtures to stay within the small boot SFS.
for name in ("serviced", "svc-env", "svc-ready", "svc-after-ready", "svc-noready"):
    stripped = out / (name + "-stripped.elf")
    subprocess.run(["strip", "--strip-debug", "-o", str(stripped), str(k / (name + "-c.elf"))], check=True)
    extras[name + ".elf"] = stripped.read_bytes()
extras.update({
    "services.conf": b"dependent /svc-good.elf base 0\nbase /svc-good.elf - 0\nbroken /svc-fail.elf - 1\nskipped /svc-good.elf broken 0\n",
    "cycle.conf": b"base /svc-good.elf - 0\na /svc-good.elf b 0\nb /svc-good.elf a 0\n",
    "unknown.conf": b"base /svc-good.elf - 0\na /svc-good.elf missing 0\n",
    "duplicate.conf": b"a /svc-good.elf - 0\na /svc-good.elf - 0\n",
    "bg.conf": b"slow /svc-slow.elf base 0 background\nquick /svc-release.elf base 0 background\nretry /svc-fail.elf base 1 background\nbase /svc-good.elf - 0\n",
    "badbg.conf": b"async /svc-good.elf - 0 background\nneeds /svc-good.elf async 0\n",
    "stop.conf": b"a /svc-term-a.elf - 0 background\nb /svc-term-b.elf - 0 background\nrequest /svc-stop-request.elf - 0 background\n",
    "ready.conf": b"backend /svc-ready.elf - 0 notify\nclient /svc-after-ready.elf backend 0 background\n",
    "notready.conf": b"backend /svc-noready.elf - 0 notify\nclient /svc-after-ready.elf backend 0 background\n",
    "env.conf": b"cfg /svc-env.elf - 0 env:PROFILE=development=local env:EMPTY=\n",
    "badenv.conf": b"base /svc-good.elf - 0\ncfg /svc-env.elf - 0 env:PROFILE=x env:PROFILE=y\n",
    "join.conf": b"joined /svc-env.elf base,cfg 0 env:PROFILE=development=local env:EMPTY=\nbase /svc-env.elf - 0 env:PROFILE=development=local env:EMPTY=\ncfg /svc-env.elf - 0 env:PROFILE=development=local env:EMPTY=\n",
    "badjoin.conf": b"joined /svc-env.elf base,cfg 0\nbase /svc-env.elf - 0 env:PROFILE=development=local env:EMPTY=\ncfg /svc-fail.elf - 0\n",
    "dupdep.conf": b"joined /svc-env.elf base,base 0\nbase /svc-release.elf - 0\n",
    "multicycle.conf": b"joined /svc-env.elf base,other 0\nbase /svc-release.elf - 0\nother /svc-env.elf joined 0\n",
    "clean.conf": b"base /svc-good.elf - 0\n",
})
build_boot_sfs(k, out/"fixture.sfs", extras)
build(k/"kernel.elf", out/"fixture.sfs", out/"fixture.iso", Path("boot/grub.cfg").resolve(), uefi_kernel=k/"kernel-uefi.elf")
PY
python3 -B "tools/$harness" --iso "$out/fixture.iso" --logs "$out/vm"
