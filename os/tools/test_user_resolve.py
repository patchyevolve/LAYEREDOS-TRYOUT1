#!/usr/bin/env python3
"""Validate USER> DNS on test-only DHCP/DNS transport with enforced Secure Boot."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from stage8_init_image import native_init_seed
from test_dns_gate import LEASE_TEST, serve
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM
from test_stage8_default_console import USER, command, poweroff


def test(build, out):
    if not LEASE_TEST:
        raise ValueError("the DNS fixture requires OPERTUR_DHCP_DNS_GATE=1")
    out.mkdir(mode=0o700)
    cert, seed = out / "vm.pem", out / "seed.json"
    unsigned, signed = out / "unsigned.efi", out / "signed.efi"
    root, template = out / "root.sfs", out / "fixture.raw"
    with tempfile.TemporaryDirectory(dir=out) as secret:
        key = Path(secret) / "vm.key"
        subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                        "-days", "1", "-sha256", "-subj", "/CN=OPERtur DNS test guest/",
                        "-keyout", str(key), "-out", str(cert)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        der = subprocess.check_output(["openssl", "x509", "-in", str(cert), "-outform", "der"])
        store_with_test_certificate(OVMF / "vars.secboot.json", der, seed)
        build_boot_sfs(build, root, native_init_seed(build), total_blocks=8192)
        native_loader(build / "kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, template, None, signed_efi=signed)

    for cpus in (1, 16):
        disk, variables = out / f"vm-{cpus}.raw", out / f"vm-{cpus}.json"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, disk], check=True)
        shutil.copyfile(seed, variables)
        log = out / f"vm-{cpus}.log"
        with socket.create_server(("127.0.0.1", 0)) as listener, ThreadPoolExecutor(1) as worker:
            listener.settimeout(120)
            port = listener.getsockname()[1]
            with log.open("xb") as stream, VM(stream, disk, variables, cpus, dns_port=port) as vm:
                served = worker.submit(serve, listener)
                vm.wait_for(SECURE, 160)
                vm.wait_for(b"[DHCP] Configuration complete", 160)
                vm.wait_for(USER, 160)
                command(vm, b"net status", b"IPv4: 192.0.2.14/27")
                command(vm, b"resolve", b"Usage: resolve [-4|-6] hostname")
                command(vm, b"resolve 'bad..test'", b"resolve: invalid hostname")
                command(vm, b"resolve service.test", b"service.test A 192.0.2.42")
                command(vm, b"resolve -6 follow.test", b"follow.test AAAA 2001:db8:0:0:0:0:0:42")
                command(vm, b"resolve -4 missing.test", b"no address found or no DNS server configured")
                command(vm, b"resolve unanswered.test", b"DNS query timed out")
                command(vm, b"resolve -4 service.test", b"service.test A 192.0.2.42")
                poweroff(vm)
            served.result(timeout=10)
        assert b"KERNEL PANIC" not in log.read_bytes()
        print(f"PASS {cpus} vCPU: leased DNS, A/AAAA, missing name, timeout and recovery",
              flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    test(Path("build").resolve(), args.out.resolve())
