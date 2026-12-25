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
if [[ -n "${OPERTUR_OS_UPDATE_SEED:-}" ]]; then
    [[ "${OPERTUR_AB_LAYOUT:-0}" == 1 && -n "${OPERTUR_UEFI_CERT:-}" ]]
    export OPERTUR_OS_UPDATE_SEED="$(realpath -e -- "$OPERTUR_OS_UPDATE_SEED")"
fi
# A disposable OTA negative-test image may contain the mutable verifier.
# Never include this fixture in the default build or a regular-user image.
if [[ "${OPERTUR_TEST_STALE_UPDATER:-0}" == 1 ]]; then
    [[ -n "${OPERTUR_OS_UPDATE_SEED:-}" && "${OPERTUR_AB_LAYOUT:-0}" == 1 &&
       -n "${OPERTUR_UEFI_CERT:-}" && -z "${OPERTUR_LOGIN_DB:-}" &&
       "${OPERTUR_FIRST_BOOT_SETUP:-0}" == 0 && ! -L "$1" && -O "$out" &&
       $(stat -c %a -- "$out") == 700 ]]
elif [[ "${OPERTUR_TEST_STALE_UPDATER:-0}" != 0 ]]; then
    echo "OPERTUR_TEST_STALE_UPDATER must be 0 or 1." >&2; exit 2
fi
if [[ -n "${OPERTUR_VM_TEST_REPO_SEED:-}" ]]; then
    [[ "${OPERTUR_FIRST_BOOT_SETUP:-0}" == 1 && "${OPERTUR_ENABLE_SUDO:-0}" == 1 &&
       -n "${OPERTUR_UEFI_CERT:-}" ]]
    export OPERTUR_VM_TEST_REPO_SEED="$(realpath -e -- "$OPERTUR_VM_TEST_REPO_SEED")"
fi
if [[ -n "${OPERTUR_UEFI_CERT:-}" || -n "${OPERTUR_UEFI_KEY:-}" ]]; then
    [[ -n "${OPERTUR_UEFI_CERT:-}" && -n "${OPERTUR_UEFI_KEY:-}" ]]
    export OPERTUR_UEFI_CERT="$(realpath -e -- "$OPERTUR_UEFI_CERT")"
    export OPERTUR_UEFI_KEY="$(realpath -e -- "$OPERTUR_UEFI_KEY")"
fi
case "${OPERTUR_FIRST_BOOT_SETUP:-0}" in
    0) ;;
    1)
        [[ -z "${OPERTUR_LOGIN_DB:-}" ]] || {
            echo "First-boot setup and a pre-provisioned database are mutually exclusive." >&2
            exit 2
        }
        ;;
    *) echo "OPERTUR_FIRST_BOOT_SETUP must be 0 or 1." >&2; exit 2 ;;
esac
case "${OPERTUR_ENABLE_SUDO:-0}" in
    0) ;;
    1) [[ "${OPERTUR_FIRST_BOOT_SETUP:-0}" == 1 ]] || {
        echo "Scoped sudo requires the first-boot owner profile." >&2
        exit 2
    } ;;
    *) echo "OPERTUR_ENABLE_SUDO must be 0 or 1." >&2; exit 2 ;;
esac
login_profile=0
if [[ -n "${OPERTUR_LOGIN_DB:-}" || "${OPERTUR_FIRST_BOOT_SETUP:-0}" == 1 ]]; then
    login_profile=1
fi
if [[ "$login_profile" == 1 ]]; then
    if [[ -z "${OPERTUR_UEFI_CERT:-}" || "${OPERTUR_RECOVERY_CONSOLE:-0}" == 1 ]]; then
        echo "Regular-user images require signing and cannot select the recovery-only profile." >&2
        exit 2
    fi
    [[ ! -L "$1" && -O "$out" && $(stat -c %a -- "$out") == 700 ]] || {
        echo "Use a private output directory (mode 700) for regular-user images." >&2
        exit 2
    }
    # Keep the final component unresolved: provision() rejects symlinks.
    if [[ -n "${OPERTUR_LOGIN_DB:-}" ]]; then
        OPERTUR_LOGIN_DB="$(realpath -e -- "$(dirname -- "$OPERTUR_LOGIN_DB")")/$(basename -- "$OPERTUR_LOGIN_DB")"
        export OPERTUR_LOGIN_DB
    fi
    umask 077
fi
cd "$(dirname "$0")/.."
repo="$PWD"
export TMPDIR="$out"
src=$(mktemp -d "$out/official-tls.XXXXXX")
tar -xjf "$archive" -C "$src"
m="$src/mbedtls-4.1.2"; b="$src/build"; p="$repo/src/https"
builtin=$(cc -print-file-name=include)
flags=(-ffreestanding -fno-stack-protector -fPIC -nostdinc -I"$p/include" -I"$repo/src/include" -isystem "$builtin")
tls_build_type=()
if [[ "$login_profile" == 1 ]]; then
    # Match build_login_console.sh; keep the standard image's build unchanged.
    tls_build_type=(-DCMAKE_BUILD_TYPE=Release)
fi
cmake -S "$m" -B "$b" "${tls_build_type[@]}" -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
 -DCMAKE_SYSTEM_NAME=Generic -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
 -DCMAKE_C_FLAGS="${flags[*]}" -DMBEDTLS_USER_CONFIG_FILE="$p/mbedtls_user.h" \
 -DTF_PSA_CRYPTO_USER_CONFIG_FILE="$p/psa_user.h"
cmake --build "$b" --target mbedtls -j2
build_type=${BUILD:-debug}
if [[ "${OPERTUR_AB_LAYOUT:-0}" == 1 ]]; then build_type=${BUILD:-release}; fi
make -j2 BUILD="$build_type" SOURCE_REV="$revision" rootfs build/kernel.elf build/kernel-uefi.elf build/pkg-c.elf build/serviced-c.elf build/init-c.elf build/dns-fixture-c.elf build/ipv6-route-fixture-c.elf build/session-console-c.elf libc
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
if [[ "$login_profile" == 1 ]]; then
    cc -O2 -Wall -Wextra -Werror "${flags[@]}" -c "$p/login_console.c" -o "$src/login_console.o"
    ld -nostdlib -pie -e _tls_entry -z stack-size=131072 --no-dynamic-linker -z max-page-size=0x1000 \
     -o "$out/login-console.elf" build/lib/libuser/crt0.o "$src"/{login_console,platform,self_relocate,tls_entry}.o \
     --start-group "$b/tf-psa-crypto/core/libtfpsacrypto.a" build/libuser/libc.a "$(cc -print-libgcc-file-name)" --end-group
    [[ -z "$(nm -u "$out/login-console.elf")" ]]
    if readelf -d "$out/login-console.elf" | grep NEEDED; then exit 1; fi
    strip --strip-all "$out/login-console.elf"
fi

if [[ "${OPERTUR_ENABLE_SUDO:-0}" == 1 ]]; then
    cc -O2 -Wall -Wextra -Werror "${flags[@]}" -c "$p/admin_sudo.c" -o "$src/admin_sudo.o"
    ld -nostdlib -pie -e _tls_entry -z stack-size=131072 --no-dynamic-linker -z max-page-size=0x1000 \
     -o "$out/sudo.elf" build/lib/libuser/crt0.o "$src"/{admin_sudo,platform,self_relocate,tls_entry}.o \
     --start-group "$b/tf-psa-crypto/core/libtfpsacrypto.a" build/libuser/libc.a "$(cc -print-libgcc-file-name)" --end-group
    [[ -z "$(nm -u "$out/sudo.elf")" ]]
    if readelf -d "$out/sudo.elf" | grep NEEDED; then exit 1; fi
    strip --strip-all "$out/sudo.elf"
    [[ "$(stat -c %s "$out/sudo.elf")" -le 1048576 ]]
fi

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

if [[ "${OPERTUR_AB_LAYOUT:-0}" == 1 ]]; then
    cc -O2 -Wall -Wextra -Werror "${flags[@]}" -c "$p/os_update_client.c" -o "$src/os_update_client.o"
    ld -nostdlib -pie -e _tls_entry -z stack-size=131072 --no-dynamic-linker -z max-page-size=0x1000 \
       -o "$out/os-update.elf" build/lib/libuser/crt0.o "$src"/{os_update_client,pkg_signature,pkg_repo_format,pkg_repo_fetch,https_client,platform,self_relocate,tls_entry}.o \
       --start-group "$b/library/"{libmbedtls.a,libmbedx509.a} "$b/tf-psa-crypto/core/libtfpsacrypto.a" \
       build/libuser/{libc,libtls}.a "$(cc -print-libgcc-file-name)" --end-group
    [[ -z "$(nm -u "$out/os-update.elf")" ]]
    if readelf -d "$out/os-update.elf" | grep NEEDED; then exit 1; fi
    strip --strip-all "$out/os-update.elf"
    [[ "$(stat -c %s "$out/os-update.elf")" -le 1048576 ]]
    verifier=$(sha256sum "$out/os-update.elf" | cut -d' ' -f1)
    printf '%s\n' "$verifier" > "$out/OS_VERIFIER_SHA256"
    make -j2 BUILD="$build_type" SOURCE_REV="$revision" OPERTUR_OS_VERIFIER_HASH="$verifier" \
        OPERTUR_OS_VERIFIER_ELF="$out/os-update.elf" build/kernel.elf build/kernel-uefi.elf
fi

python3 -B - "$iso" "$revision" "$ca" "$m" <<'PY'
import os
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
         "https-get.elf": (iso.parent/"https-get.elf").read_bytes(),
         "pkg.elf": (iso.parent/"pkg.elf").read_bytes(),
         "ca-bundle.pem": ca.read_bytes(), "mbedtls-license.txt": (mbed/"LICENSE").read_bytes()}
if os.environ.get("OPERTUR_TEST_STALE_UPDATER") == "1":
    # Same executable as the base signed slot, but intentionally mutable
    # disk bytes. After promotion it remains the old verifier.
    extra["os-update.elf"] = (iso.parent/"os-update.elf").read_bytes()
if os.environ.get("OPERTUR_OS_UPDATE_SEED"):
    profile = Path(os.environ["OPERTUR_OS_UPDATE_SEED"])
    for name, ceiling in (("os-update.conf", 1024), ("os-update-ca.der", 262144),
                          ("os-update-key.der", 1024)):
        contents = (profile/name).read_bytes()
        if not 0 < len(contents) <= ceiling:
            raise ValueError(f"invalid OS update profile: {name}")
        extra[name] = contents
    if os.environ.get("OPERTUR_TEST_PKG_SEED") == "1":
        for name in ("pkg-repo.conf", "pkg-publisher.der"):
            contents = (profile/name).read_bytes()
            if not 0 < len(contents) <= 1024:
                raise ValueError(f"invalid package test profile: {name}")
            extra[name] = contents
from stage8_init_image import native_init_seed
login_db = os.environ.get("OPERTUR_LOGIN_DB")
setup = os.environ.get("OPERTUR_FIRST_BOOT_SETUP") == "1"
extra.update(native_init_seed(work, recovery_only=bool(login_db) or setup or
                             os.environ.get("OPERTUR_RECOVERY_CONSOLE") == "1"))
sfs_options = {}
if login_db:
    from regular_user_image import provision
    account_files, sfs_options = provision(Path(login_db), iso.parent / "login-console.elf")
    extra.update(account_files)
if setup:
    from mksfs import SFS_MAGIC_OWNERS
    extra.update({"init.login": b"required\n", "etc/opertu-first-boot": b"owner-v1\n",
                  "login-console.elf": (iso.parent / "login-console.elf").read_bytes()})
    sfs_options = {"format_magic": SFS_MAGIC_OWNERS,
                   "directories": {"home": (0, 0, 0o755)},
                   "file_modes": {"etc/opertu-first-boot": 0o600}}
if os.environ.get("OPERTUR_ENABLE_SUDO") == "1":
    extra.update({"init.sudo": b"required\n", "sudo.elf": (iso.parent / "sudo.elf").read_bytes()})
    sfs_options["file_modes"]["init.sudo"] = 0o600
# The launcher may enroll a disposable repository for acceptance only.
if os.environ.get("OPERTUR_VM_TEST_REPO_SEED"):
    import hashlib
    seed = Path(os.environ["OPERTUR_VM_TEST_REPO_SEED"])
    for name, target, cap in (
        ("pkg-repo.conf", "pkg-repo.conf", 1024),
        ("repo-ca.der", "repo-ca.der", 8192),
        ("publisher.der", "pkg-keys/publisher.der", 1024),
    ):
        contents = (seed/name).read_bytes()
        if not 0 < len(contents) <= cap:
            raise ValueError(f"invalid disposable package fixture: {name}")
        extra[target] = contents
    extra["pkg-repo.pin"] = hashlib.sha256(extra["pkg-repo.conf"]).hexdigest().encode() + b"\n"
    sfs_options["file_modes"]["pkg-repo.pin"] = 0o600
    sfs_options["directories"]["packages"] = (0, 0, 0o755)
for name in ("dns-fixture", "ipv6-route-fixture"):
    extra[name + ".elf"] = (work / (name + "-c.elf")).read_bytes()
root = iso.with_suffix(".sfs")
# The maintained TLS client and CA store need a larger installer seed.
build_boot_sfs(work, root, extra, total_blocks=12288 if os.environ.get("OPERTUR_AB_LAYOUT") == "1" else 8192,
               **sfs_options)
if not login_db and not setup:
    build(work/"kernel.elf", root, iso, Path("boot/grub.cfg").resolve(), uefi_kernel=work/"kernel-uefi.elf")
if os.environ.get("OPERTUR_UEFI_CERT"):
    from mk_secure_install_iso import build as build_secure
    secure = iso.parent / f"opertur-secure-install-{sys.argv[2]}.iso"
    if secure.exists():
        raise FileExistsError(secure)
    build_secure(work/"kernel-uefi.elf", root, secure,
                 Path(os.environ["OPERTUR_UEFI_CERT"]), Path(os.environ["OPERTUR_UEFI_KEY"]),
                 updates=os.environ.get("OPERTUR_AB_LAYOUT") == "1",
                 efi_copy=iso.parent/"signed-installer.efi" if os.environ.get("OPERTUR_VERIFY_MEDIA") == "1" else None,
                 slot_output=iso.parent/"os-update.efi" if os.environ.get("OPERTUR_AB_LAYOUT") == "1" else None)
PY
if [[ "$login_profile" == 1 ]]; then
    name="opertur-secure-install-$revision.iso"
    (cd "$out" && sha256sum "$name" > "$name.sha256")
else
    (cd "$out" && sha256sum "$(basename "$iso")" > "$(basename "$iso").sha256")
fi
