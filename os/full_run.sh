#!/usr/bin/env bash
# Compatibility entry point for a visible, interactive prebuilt-kernel run.
set -euo pipefail
script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
exec "$script_dir/run.sh" existing "$@"
