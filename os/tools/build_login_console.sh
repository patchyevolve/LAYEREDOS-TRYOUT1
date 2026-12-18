#!/usr/bin/env bash
set -euo pipefail
[[ $# == 2 ]] || { echo 'usage: build_login_console.sh NEW_OUTPUT_DIR MBEDTLS_4_1_2_ARCHIVE' >&2; exit 2; }
archive=$(realpath -e -- "$2")
[[ "$(sha256sum "$archive" | cut -d' ' -f1)" = 392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126 ]]
mkdir -m 700 -- "$1"
out=$(realpath -- "$1")
cd "$(dirname -- "$0")/.."
export TMPDIR="$out"
tar -xjf "$archive" -C "$out"
m="$out/mbedtls-4.1.2"; b="$out/build"; p="$PWD/src/https"
builtin=$(cc -print-file-name=include)
flags=(-ffreestanding -fno-stack-protector -fPIC -nostdinc -I"$p/include" -I"$PWD/src/include" -isystem "$builtin")
cmake -S "$m" -B "$b" -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
 -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_NAME=Generic -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
 -DCMAKE_C_FLAGS="${flags[*]}" -DMBEDTLS_USER_CONFIG_FILE="$p/mbedtls_user.h" \
 -DTF_PSA_CRYPTO_USER_CONFIG_FILE="$p/psa_user.h"
cmake --build "$b" --target mbedtls -j2
make -j2 libc
flags+=(-I"$m/include" -I"$m/tf-psa-crypto/include" -I"$m/tf-psa-crypto/drivers/builtin/include" -I"$b/tf-psa-crypto/include"
 "-DMBEDTLS_USER_CONFIG_FILE=\"$p/mbedtls_user.h\"" "-DTF_PSA_CRYPTO_USER_CONFIG_FILE=\"$p/psa_user.h\"")
for unit in login_console platform self_relocate; do
    cc -O2 -Wall -Wextra -Werror "${flags[@]}" -c "$p/$unit.c" -o "$out/$unit.o"
done
cc -c "$p/tls_entry.S" -o "$out/tls_entry.o"
ld -nostdlib -pie -e _tls_entry -z stack-size=131072 --no-dynamic-linker -z max-page-size=0x1000 \
 -o "$out/login-console.elf" build/lib/libuser/crt0.o "$out"/{login_console,platform,self_relocate,tls_entry}.o \
 --start-group "$b/tf-psa-crypto/core/libtfpsacrypto.a" build/libuser/libc.a "$(cc -print-libgcc-file-name)" --end-group
[[ -z "$(nm -u "$out/login-console.elf")" ]]
! readelf -d "$out/login-console.elf" | grep -q NEEDED
[[ "$(stat -c %s "$out/login-console.elf")" -le 1048576 ]]
