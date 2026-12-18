#!/usr/bin/env bash
# Run a kit with a preseeded public test key in a private, disposable OVMF store.
set -euo pipefail
cd "$(dirname "$0")"
case "$PWD" in *,*) echo "QEMU cannot use a kit path containing a comma" >&2; exit 2;; esac
ovmf=/usr/share/edk2/ovmf/OVMF.qemuvars.fd
[[ -f "$ovmf" && -f trusted-vars.json ]] || { echo "Missing OVMF or trusted-vars.json"; exit 2; }
IFS= read -r revision < SOURCE_REVISION
[[ "$revision" =~ ^[0-9a-f]{40}$ ]]
disk="$PWD/secure-test-nvme.raw"
vars="$PWD/secure-test-vars.json"
avail=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
if ((avail < 6291456)); then
    echo "Need 6 GiB available on the host before starting the VM." >&2
    exit 1
fi
exec 9>"$PWD/.secure-test.lock"
flock -n 9 || { echo "The kit VM is already running." >&2; exit 1; }
cpus=${OPERTUR_VM_CPUS:-16}
case "$cpus" in 1|16) ;; *) echo "VM CPU profile must be 1 or 16."; exit 2;; esac
media=()
case "${1:-}" in
    install)
        [[ ! -e "$disk" && ! -L "$disk" ]] || { echo "Refusing to replace $disk"; exit 2; }
        [[ -f "opertur-secure-install-$revision.iso" ]]
        (set -o noclobber; : > "$disk")
        truncate -s 2G -- "$disk"
        media=(-boot d -cdrom "$PWD/opertur-secure-install-$revision.iso" -nic none)
        ;;
    boot)
        [[ -f "$disk" && ! -L "$disk" ]] || { echo "Run install first."; exit 2; }
        media=(-boot c -nic user,restrict=on,model=e1000)
        if [[ -n "${OPERTUR_REPO_HOST_PORT:-}" ]]; then
            [[ "$OPERTUR_REPO_HOST_PORT" =~ ^[1-9][0-9]{0,4}$ ]] &&
                ((OPERTUR_REPO_HOST_PORT <= 65535)) || { echo "Invalid repository port"; exit 2; }
            command -v nc >/dev/null
            media=(-boot c -netdev
                "user,id=osrepo,restrict=on,guestfwd=tcp:10.0.2.100:8443-cmd:nc 127.0.0.1 $OPERTUR_REPO_HOST_PORT"
                -device e1000,netdev=osrepo)
        fi
        ;;
    online)
        [[ -f "$disk" && ! -L "$disk" ]] || { echo "Run install first."; exit 2; }
        # Explicit IPv4 outbound NAT. No inbound forwarding or host firewall changes.
        # Keep the ordinary boot mode restricted to the isolated repository.
        echo "Online mode: outbound IPv4 NAT; no inbound forwarding."
        media=(-boot c -netdev user,id=wan,restrict=off,ipv6=off -device e1000,netdev=wan)
        ;;
    *) echo "Usage: $0 {install|boot|online}" >&2; exit 2;;
esac
# Install and boot use the same allowlist, but set no permanent EFI boot entries.
var_tmp=$(mktemp "$PWD/.secure-vars.XXXXXX")
cat trusted-vars.json > "$var_tmp"
mv -T -- "$var_tmp" "$vars"
exec qemu-system-x86_64 -accel tcg,thread=multi -machine q35,smm=off \
    -smp "$cpus" -m 1024 -cpu qemu64,+rdrand -display none -monitor none -no-reboot \
    -chardev stdio,id=opertur_console,mux=on,signal=off -serial chardev:opertur_console \
    -bios "$ovmf" -device "uefi-vars-x64,jsonfile=$vars,force-secure-boot=on" \
    -drive "file=$disk,format=raw,cache=directsync,if=none,id=nvme_test" \
    -device nvme,serial=opertur-install,mqes=7,drive=nvme_test "${media[@]}"
