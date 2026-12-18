#!/usr/bin/env bash
set -euo pipefail
out=$(realpath -m "$1")
version=${2:-1.0}
case "$version" in
    1.0) expect=42; bonus=2; factor=1 ;;
    2.0) expect=84; bonus=4; factor=2 ;;
    *) echo "example versions are 1.0 and 2.0" >&2; exit 2 ;;
esac
mkdir -- "$out"
cd "$(dirname "$0")/.."
make -j2 libc
flags=(-ffreestanding -m64 -mno-red-zone -fPIC -fno-stack-protector -fno-builtin -fno-omit-frame-pointer -O2 -I src/include "-DDEP_EXPECT=$expect" "-DDEP_BONUS=$bonus" "-DDEP_FACTOR=$factor")
for f in base math app; do cc "${flags[@]}" -c "examples/deps/$f.c" -o "$out/$f.o"; done
ld -nostdlib -shared -z max-page-size=0x1000 -soname depbase-$version.so -o "$out/depbase-$version.so" "$out/base.o"
ld -nostdlib -shared -z max-page-size=0x1000 -soname depmath-$version.so -o "$out/depmath-$version.so" "$out/math.o" "$out/depbase-$version.so"
ld -nostdlib -pie -dynamic-linker /ld.so -z max-page-size=0x1000 -rpath-link "$out" \
   -o "$out/dep-app.elf" build/lib/libuser/crt0.o "$out/app.o" "$out/depmath-$version.so" -Lbuild/libuser -lc
strip --strip-all "$out/dep-app.elf" "$out/depmath-$version.so" "$out/depbase-$version.so"
python3 -B tools/make_command_pkg.py --kind app --requires "depmath=$version" dep-app "$version" "$out/dep-app.elf" "$out/dep-app.pkg"
python3 -B tools/make_command_pkg.py --kind library --requires "depbase=$version" depmath "$version" "$out/depmath-$version.so" "$out/depmath.pkg"
python3 -B tools/make_command_pkg.py --kind library depbase "$version" "$out/depbase-$version.so" "$out/depbase.pkg"
