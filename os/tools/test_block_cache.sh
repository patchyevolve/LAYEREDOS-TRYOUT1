#!/usr/bin/env bash
# Exercise the actual cache code with synchronous, deterministic mock devices.
set -euo pipefail
cd "$(dirname "$0")/.."
d=$(mktemp -d)
trap 'rm -r -- "$d"' EXIT
sed '/^#include /d' src/kernel/block.c > "$d/block_under_test.inc"
"${CC:-cc}" -std=c11 -O2 -I "$d" tools/test_block_cache.c -o "$d/check"
"$d/check"
