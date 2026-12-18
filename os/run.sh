#!/usr/bin/env bash
# OPERtur/TRY1 OS - quick build, run and test entry point.
set -euo pipefail

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
mode=${1:-run}
if (( $# )); then shift; fi

usage() {
    cat <<'HELP'
Usage: run.sh [run|headless|test|debug|monitor|clean|rebuild]
       run.sh service-smoke [--cpus 1|16]
       run.sh existing [--kernel PATH] [--reboot|--no-reboot]
       run.sh --help

run (default) keeps the normal Makefile build-and-run workflow.
service-smoke checks native init dependency recovery from the local build.
It boots a disposable disk; defaults to 1 vCPU (use --cpus 16 for SMP).
existing boots a prebuilt kernel directly in QEMU without invoking make.
Default kernel: build/kernel.elf beside this script.
A custom --kernel PATH is relative to the caller's directory.
--no-reboot (default): exit QEMU when the guest resets.
--reboot: allow guest resets to reboot immediately.
Set QEMU to override the qemu-system-x86_64 executable.
Install/UEFI testing uses the separate ISO/disk launcher.
HELP
}

bad_usage() {
    printf 'run.sh: %s\n' "$*" >&2
    usage >&2
    exit 2
}

case "$mode" in
    -h|--help|help)
        usage
        ;;
    existing)
        kernel=$script_dir/build/kernel.elf
        reboot=(-no-reboot)
        while (( $# )); do
            case "$1" in
                --kernel)
                    (( $# > 1 )) && [[ -n $2 && $2 != --* ]] ||
                        bad_usage '--kernel requires a path'
                    kernel=$2
                    shift
                    ;;
                --reboot) reboot=() ;;
                --no-reboot) reboot=(-no-reboot) ;;
                -h|--help) usage; exit 0 ;;
                *) bad_usage "unknown option: $1" ;;
            esac
            shift
        done
        [[ -f $kernel && -r $kernel ]] || {
            printf 'run.sh: Cannot read kernel: %s\nBuild it with make all or pass --kernel PATH.\n' "$kernel" >&2
            exit 1
        }
        qemu=${QEMU:-qemu-system-x86_64}
        command -v -- "$qemu" >/dev/null || {
            printf 'run.sh: QEMU executable not found: %s\n' "$qemu" >&2
            exit 127
        }
        exec "$qemu" -kernel "$kernel" -display none -monitor none \
            -chardev stdio,id=console,signal=off -serial chardev:console \
            -m 512M "${reboot[@]}" -nic user,model=e1000
        ;;
    service-smoke)
        exec bash "$script_dir/tools/run_service_deps_gate.sh" --direct "$@"
        ;;
    run|headless|test|debug|monitor|clean|rebuild)
        (( $# == 0 )) || bad_usage "unexpected arguments for $mode"
        exec make -C "$script_dir" "$mode"
        ;;
    *) bad_usage "unknown mode: $mode" ;;
esac
