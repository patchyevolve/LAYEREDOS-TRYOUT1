#!/usr/bin/env python3
"""Default native console qualification on isolated 2 GiB Secure Boot disks."""
import argparse
from pathlib import Path
import shutil
import subprocess

from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
import mk_uefi_disk
from stage8_init_image import native_init_seed
from test_secure_diag import store_with_test_certificate
from test_guest_console import recover_guest
from test_service_log_rotation import OVMF, SECURE, VM

USER, RECOVERY = b"USER> ", b"OS> "


def command(vm, line, expected, prompt=USER):
    vm.send(line + b"\r")
    log = vm.wait_for(prompt, 60)
    assert expected in log, (line, log[-1500:])


def poweroff(vm):
    vm.send(b"poweroff\r")  # VM.send checks the child executable.
    vm.wait_for(b"[POWER] Block cache synced", 80)
    vm.wait_for(b"System poweroff.", 40)
    assert vm.process.wait(15) == 0


def test(build, out):
    out.mkdir()
    key, cert, seed = (out/f for f in ("vm.key", "vm.pem", "seed.json"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "3", "-sha256", "-subj", "/CN=OPERtur disposable native console/",
                    "-keyout", str(key), "-out", str(cert)], check=True)
    store_with_test_certificate(OVMF/"vars.secboot.json", subprocess.check_output(
        ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)

    files = native_init_seed(build)
    files["init.default"] += b"hello /hello-dyn.elf - 0\n"
    for name in ("console-signal", "pipe-lifetime", "recovery-stdio"):
        files[name + ".elf"] = (build/(name + "-c.elf")).read_bytes()

    def disk(name, extra, signed):
        root, raw = out/f"{name}.sfs", out/f"{name}.raw"
        build_boot_sfs(build, root, extra, total_blocks=8192)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, raw, None, signed_efi=signed)
        return raw

    unsigned, signed = out/"unsigned.efi", out/"signed.efi"
    try:
        native_loader(build/"kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        template = disk("default", files, signed)
        broken = disk("failed-console", {**files, "session-console.elf":
                      (build/"console-failure-c.elf").read_bytes()}, signed)
    finally:
        key.unlink()

    def start(name, path, cpus):
        variables = out/f"{name}.json"
        shutil.copyfile(seed, variables)
        return VM((out/f"{name}.log").open("xb"), path, variables, cpus)

    for cpu in (1, 16):
        scratch = out/f"native-{cpu}.raw"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, scratch], check=True)
        with start(f"boot-{cpu}", scratch, cpu) as vm, vm.log:
            vm.wait_for(SECURE, 160)
            boot = vm.wait_for(b"type recovery for the kernel shell", 160)
            assert b"INIT: ready as PID 1" in boot
            if cpu == 16:
                assert b"[SMP] 15/15 AP(s) online" in boot
            vm.wait_for(USER, 35)
            command(vm, b"help", b"logread")
            command(vm, b"run /hello-c.elf", b"=== ALL TESTS PASSED ===")
            command(vm, b"run /pipe-lifetime.elf", b"PIPE LIFETIME PASS")
            vm.send(b"run /console-signal.elf\r")
            vm.wait_for(b"FOREGROUND TEST READY", 35)
            vm.send(b"\x03")
            assert b"FOREGROUND CHILD HANDLED SIGINT" in vm.wait_for(USER, 35)
            vm.send(b"\x03")
            command(vm, b"version", b"OPERtur userspace console")
            # Init launches the shell and the supervisor independently.
            # A prompt does not imply that the one-shot writer has finished.
            if b"INIT: supervisor exited 0; remaining as reaper" not in (
                    out/f"boot-{cpu}.log").read_bytes():
                vm.wait_for(b"INIT: supervisor exited 0; remaining as reaper", 60)
            command(vm, b"logread", b"hello-dyn ALL TESTS PASSED")
            vm.send(b"echo PROFILE_RECOVERY_READY\r")
            vm.wait_for(b"\r\nPROFILE_RECOVERY_READY\r\n", 45)
            recover_guest(vm)
            command(vm, b"echo KERNEL_RECOVERY_WORKS", b"\r\nKERNEL_RECOVERY_WORKS\r\n", RECOVERY)
            vm.send(b"run /recovery-stdio.elf\r")
            banner=vm.wait_for(b"RECOVERY STDIN READY",45)
            assert b"RECOVERY STDOUT PASS" in banner and b"RECOVERY STDERR PASS" in banner
            vm.send(b"q\r")
            assert b"RECOVERY STDIN PASS" in vm.wait_for(RECOVERY,45)
            vm.send(b"run /console-signal.elf\r")
            vm.wait_for(b"FOREGROUND TEST READY",45)
            vm.send(b"\x03")
            assert b"FOREGROUND CHILD HANDLED SIGINT" in vm.wait_for(RECOVERY,45)
            command(vm, b"rm /init.console", b"rm /init.console", RECOVERY)
            command(vm, b"cat /init.console", b"not found", RECOVERY)
            poweroff(vm)

        with start(f"optout-{cpu}", scratch, cpu) as vm, vm.log:
            vm.wait_for(SECURE, 160)
            vm.wait_for(b"SERVICED: finished successfully", 160)
            vm.send(b"echo OPT_OUT_PERSISTED\r")
            result = vm.wait_for(b"\r\nOPT_OUT_PERSISTED\r\n", 45)
            assert USER not in result
            vm.wait_for(RECOVERY, 30)
            poweroff(vm)
        assert USER not in (out/f"optout-{cpu}.log").read_bytes()
        print(f"PASS {cpu} vCPU: normal console, foreground Ctrl+C, logread, recovery and cold opt-out", flush=True)

    with start("abnormal", broken, 1) as vm, vm.log:
        vm.wait_for(SECURE, 160)
        vm.wait_for(b"CONSOLE FAILURE FIXTURE CLAIMED", 160)
        vm.send(b"die\r")
        vm.wait_for(b"Recovery console restored.", 60)
        vm.wait_for(RECOVERY, 40)
        command(vm, b"echo RECOVERY_AFTER_FAILURE", b"\r\nRECOVERY_AFTER_FAILURE\r\n", RECOVERY)
        poweroff(vm)
    data = (out/"abnormal.log").read_bytes()
    assert b"INIT: console service exited 42" in data, data[-2000:]
    print("PASS console abnormal exit: PID 1 reaped status 42 and kernel recovery took over", flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("out", type=Path)
    args = p.parse_args()
    test(Path("build").resolve(), args.out.resolve())
