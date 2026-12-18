#!/usr/bin/env bash
set -euo pipefail
if [[ $# != 4 ]]; then
    echo "usage: $0 OUTPUT_DIR SOURCE_COMMIT MBEDTLS_4_1_2_ARCHIVE DATED_CA_BUNDLE" >&2
    exit 2
fi
mkdir -p -- "$1"
out=$(realpath -- "$1")
revision=$2; archive=$(realpath -- "$3"); ca=$(realpath -- "$4")
[[ $revision =~ ^[a-f0-9]{40}$ ]]
[[ $(sha256sum "$archive" | cut -d' ' -f1) = 392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126 ]]
[[ $(sha256sum "$ca" | cut -d' ' -f1) = e356a5219f234da64b8589947e3a6f1ed9fc0906358c8d354d804bf3c0ff2f12 ]]
iso="$out/opertur-network-$revision.iso"
[[ ! -e "$iso" ]]
cd "$(dirname "$0")/.."
repo="$PWD"
export TMPDIR="$out"
src=$(mktemp -d "$out/official-tls.XXXXXX")
tar -xjf "$archive" -C "$src"
m="$src/mbedtls-4.1.2"; b="$src/build"; p="$repo/src/https"
builtin=$(cc -print-file-name=include)
flags=(-ffreestanding -fno-stack-protector -fPIC -nostdinc -I"$p/include" -I"$repo/src/include" -isystem "$builtin")
cmake -S "$m" -B "$b" -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
 -DCMAKE_SYSTEM_NAME=Generic -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
 -DCMAKE_C_FLAGS="${flags[*]}" -DMBEDTLS_USER_CONFIG_FILE="$p/mbedtls_user.h" \
 -DTF_PSA_CRYPTO_USER_CONFIG_FILE="$p/psa_user.h"
cmake --build "$b" --target mbedtls -j2
make -j2 rootfs build/kernel.elf build/kernel-uefi.elf build/pkg-c.elf build/serviced-c.elf build/init-c.elf build/dns-fixture-c.elf build/ipv6-route-fixture-c.elf build/session-console-c.elf libc
flags+=(-I"$m/include" -I"$m/tf-psa-crypto/include" -I"$m/tf-psa-crypto/drivers/builtin/include" -I"$b/tf-psa-crypto/include"
 "-DMBEDTLS_USER_CONFIG_FILE=\"$p/mbedtls_user.h\"" "-DTF_PSA_CRYPTO_USER_CONFIG_FILE=\"$p/psa_user.h\"")
for unit in platform https_client https_get self_relocate; do
    cc -O2 -Wall -Wextra "${flags[@]}" -c "$p/$unit.c" -o "$src/$unit.o"
done
cc -c "$p/tls_entry.S" -o "$src/tls_entry.o"
ld -nostdlib -pie -e _tls_entry -z stack-size=131072 --no-dynamic-linker -z max-page-size=0x1000 \
 -o "$out/https-get.elf" build/lib/libuser/crt0.o "$src"/{platform,https_client,https_get,self_relocate,tls_entry}.o \
 --start-group "$b/library/"{libmbedtls.a,libmbedx509.a} "$b/tf-psa-crypto/core/libtfpsacrypto.a" \
 build/libuser/libc.a "$(cc -print-libgcc-file-name)" --end-group
[[ -z "$(nm -u "$out/https-get.elf")" ]]
if readelf -d "$out/https-get.elf" | grep NEEDED; then
    echo "Unexpected shared-library dependency in guest executable" >&2
    exit 1
fi
[[ "$(stat -c %s "$out/https-get.elf")" -le 1048576 ]]
# Use the same pinned maintained crypto build for signed offline packages.
# Fault injection belongs only in a non-release fixture pkg.elf.
dep_flags=()
if [[ "${OPERTUR_DEP_CRASH_FIXTURE:-0}" == 1 ]]; then
    dep_flags=(-DPKG_DEP_TEST)
fi
for spec in "boot/pkg-c" "https/pkg_signature" "https/pkg_repo_format" "https/pkg_repo_fetch"; do
    cc -O2 -Wall -Wextra -Werror -DPKG_SIGNED -DPKG_REPO "${dep_flags[@]}" "${flags[@]}" -c "$repo/src/$spec.c" -o "$src/${spec##*/}.o"
done
ld -nostdlib -pie -e _tls_entry -z stack-size=131072 --no-dynamic-linker -z max-page-size=0x1000 \
 -o "$out/pkg.elf" build/lib/libuser/crt0.o "$src"/{pkg-c,pkg_signature,pkg_repo_format,pkg_repo_fetch,https_client,platform,self_relocate,tls_entry}.o \
 --start-group "$b/library/"{libmbedtls.a,libmbedx509.a} "$b/tf-psa-crypto/core/libtfpsacrypto.a" build/libuser/{libc,libtls}.a \
 "$(cc -print-libgcc-file-name)" --end-group
[[ -z "$(nm -u "$out/pkg.elf")" ]]
if readelf -d "$out/pkg.elf" | grep NEEDED; then
    echo "Unexpected shared-library dependency in package verifier" >&2
    exit 1
fi
# Drop build-path-dependent symbol metadata; the guest loader uses the
# program headers and dynamic relocation table, which strip preserves.
strip --strip-all "$out/pkg.elf"
[[ "$(stat -c %s "$out/pkg.elf")" -le 1310720 ]]

python3 -B - "$iso" "$revision" "$ca" "$m" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, "tools")
from mksfs import build_boot_sfs
from mk_bios_iso import build
iso, ca, mbed = map(Path, (sys.argv[1], sys.argv[3], sys.argv[4]))
work = Path("build").resolve()
msg = (
    f"OPERtur Stage 8 development build {sys.argv[2]}\n"
    "Networking, HTTPS and signed package installs; deliberately limited to tested profiles.\n"
    "Mbed TLS 4.1.2 LTS https://github.com/Mbed-TLS/mbedtls/releases/tag/mbedtls-4.1.2\n"
    "CA roots: curl Mozilla extract dated 2026-12-03, MPL-2.0 https://curl.se/docs/caextract.html\n"
    "The bundle does not carry Firefox-specific policy constraints.\n"
).encode()
extra = {"stage8-build.txt": msg,
         "init.autostart": b"enabled\n",
         "init.default": b"# Safe default: configure services in /etc/init.conf.\n",
         "https-get.elf": (iso.parent/"https-get.elf").read_bytes(),
         "pkg.elf": (iso.parent/"pkg.elf").read_bytes(),
         "ca-bundle.pem": ca.read_bytes(), "mbedtls-license.txt": (mbed/"LICENSE").read_bytes()}
for name in ("serviced", "init", "dns-fixture", "ipv6-route-fixture", "session-console"):
    extra[name + ".elf"] = (work / (name + "-c.elf")).read_bytes()
root = iso.with_suffix(".sfs")
# The maintained TLS client and CA store need a larger installer seed.
build_boot_sfs(work, root, extra, total_blocks=8192)
build(work/"kernel.elf", root, iso, Path("boot/grub.cfg").resolve(), uefi_kernel=work/"kernel-uefi.elf")
PY
(cd "$out" && sha256sum "$(basename "$iso")" > "$(basename "$iso").sha256")
