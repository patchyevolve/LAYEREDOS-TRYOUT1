#!/usr/bin/env bash
# Full installed UEFI profile; run.sh remains the quick direct-kernel path.
set -euo pipefail
os_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
exec python3 -B "$os_dir/tools/run_full_vm.py" "$@"
