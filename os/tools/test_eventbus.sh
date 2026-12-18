#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
d=$(mktemp -d)
trap 'rm -r -- "$d"' EXIT
"${CC:-cc}" -std=gnu11 -O2 -ffreestanding -ffunction-sections -fdata-sections \
  -Isrc/include -Isrc/kernel -c src/kernel/eventbus.c -o "$d/eventbus.o"
"${CC:-cc}" -std=gnu11 -O2 -pthread -Wall -Wextra -Werror \
  -iquote src/include -iquote src/kernel tools/test_eventbus.c "$d/eventbus.o" \
  -Wl,--gc-sections -o "$d/check"
timeout 15 "$d/check"
