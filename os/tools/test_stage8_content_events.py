#!/usr/bin/env python3
"""Verify SFS and tmpfs content events via a scratch PID 1 with Secure Boot on."""
import argparse
from pathlib import Path
import shutil
import subprocess

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM

def test(out):
    out.mkdir()
    build = Path("build").resolve()
    key, cert, seed = (out/f for f in ("key.pem", "cert.pem", "seed.json"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "3", "-sha256", "-subj", "/CN=OPERtur disposable content tests/",
                    "-keyout", str(key), "-out", str(cert)], check=True)
    store_with_test_certificate(OVMF/"vars.secboot.json", subprocess.check_output(
        ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)
    root, disk, unsigned, signed = (out/f for f in ("content.sfs", "template.raw", "unsigned.efi", "signed.efi"))
    build_boot_sfs(build, root, {"init.elf": (build/"content-event-gate-c.elf").read_bytes(),
                               "init.autostart": b"enabled\n"}, total_blocks=8192)
    try:
        native_loader(build/"kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, disk, None, signed_efi=signed)
    finally:
        key.unlink()

    for cpu in (1, 16):
        work, vars_ = out/f"content-{cpu}.raw", out/f"content-{cpu}.json"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", disk, work], check=True)
        shutil.copyfile(seed, vars_)
        logfile = out/f"content-{cpu}.log"
        with logfile.open("xb") as log, VM(log, work, vars_, cpu) as vm:
            vm.wait_for(SECURE, 150)
            boot = vm.wait_for(b"CONTENT-EVENT PASS:", 160)
            assert b"ACTIVITY FAIL" not in boot
            if cpu > 1:
                assert b"[SMP] 15/15 AP(s) online" in boot
            vm.send(b"poweroff\r")
            vm.wait_for(b"[POWER] Block cache synced", 60)
            vm.wait_for(b"System poweroff.", 60)
            assert vm.process.wait(15) == 0
        assert b"KERNEL PANIC" not in logfile.read_bytes()
        print(f"PASS {cpu} vCPU: privileged content events from SFS/tmpfs and orderly poweroff", flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("out", type=Path)
    p.add_argument("--build", action="store_true")
    a = p.parse_args()
    if a.build:
        subprocess.run(["make", "-j2", "rootfs", "build/kernel-uefi.elf",
                        "build/content-event-gate-c.elf"], check=True)
    test(a.out.resolve())
