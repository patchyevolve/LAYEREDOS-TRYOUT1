#!/usr/bin/env python3
"""Test the shared package-view selector with genuine QEMU process power cuts."""
import argparse
import shutil
import subprocess
from pathlib import Path

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from stage8_init_image import native_init_seed
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import VM, SECURE, OVMF, executable


def run(out, build):
    out.mkdir(mode=0o700)
    key, cert, seed, root, template, unsigned, signed = (out / suffix for suffix in
        ("key.pem", "cert.pem", "seed.json", "root.sfs", "template.raw", "unsigned.efi", "signed.efi"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "3", "-sha256", "-subj", "/CN=OPERtur disposable package view/",
                    "-keyout", str(key), "-out", str(cert)], check=True)
    try:
        store_with_test_certificate(OVMF/"vars.secboot.json", subprocess.check_output(
            ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)
        files = native_init_seed(build, recovery_only=True)
        files["view-gate.elf"] = (build/"pkg-view-gate-c.elf").read_bytes()
        build_boot_sfs(build, root, files, total_blocks=8192)
        native_loader(build/"kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, template, None, signed_efi=signed)
    finally:
        key.unlink()
    for cpus in (1, 16):
        disk, vars_ = out/f"{cpus}.raw", out/f"{cpus}.json"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, disk], check=True)
        shutil.copyfile(seed, vars_)
        for phase in (1, 2, 3):
            trace = out/f"{cpus}-{phase}.log"
            with trace.open("xb") as log, VM(log, disk, vars_, cpus) as vm:
                vm.wait_for(SECURE, 150)
                boot = vm.wait_for(b"SERVICED: finished successfully", 160)
                if cpus > 1: assert b"[SMP] 15/15 AP(s) online" in boot
                vm.wait_for(b"INIT: supervisor exited 0; remaining as reaper",35)
                vm.send(f"run /view-gate.elf {phase}\r".encode())
                vm.wait_for(f"VIEW PASS phase {phase}:".encode(), 60)
                if phase < 3:
                    assert executable(vm.process.pid) == "qemu-system-x86_64"
                    vm.cut()
                    vm.process.wait(15)
                else:
                    vm.wait_for(b"OS> ", 10)
                    vm.send(b"poweroff\r")
                    vm.wait_for(b"System poweroff.", 60)
                    assert vm.process.wait(15) == 0
            assert b"KERNEL PANIC" not in trace.read_bytes()
        print(f"PASS {cpus} vCPU: hidden staging, torn selector, two guest power cuts, and rollback", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    spec = parser.parse_args()
    run(spec.out.resolve(), Path("build").resolve())
