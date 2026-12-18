#!/usr/bin/env python3
"""Secure Boot read-only recovery when the installed root cannot be found."""
import argparse
from pathlib import Path
import shutil
import subprocess

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from test_bios_iso import checksum
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM


def test(out):
    out.mkdir()
    key, cert, seed = (out / n for n in ("vm.key", "vm.pem", "vars.json"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "1", "-sha256", "-subj", "/CN=OPERtur missing root fixture/",
                    "-keyout", str(key), "-out", str(cert)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    store_with_test_certificate(OVMF / "vars.secboot.json", subprocess.check_output(
        ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)
    build = Path("build").resolve()
    root, raw = out / "root.sfs", out / "missing-root.raw"
    try:
        unsigned, signed = out / "unsigned.efi", out / "signed.efi"
        native_loader(build / "kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        build_boot_sfs(build, root)
        mk_uefi_disk.build_uefi_disk(None, root, raw, None, signed_efi=signed)
    finally:
        key.unlink()
    with raw.open("r+b") as f:
        f.seek(mk_uefi_disk.SFS_START * mk_uefi_disk.SECTOR)
        f.write(b"MISS")  # Only the disposable partition's SFS magic.
    before = checksum(raw)
    prompt = b"OS> "
    for cpu in (1, 16):
        var = out / f"boot-{cpu}.json"
        log = out / f"boot-{cpu}.log"
        shutil.copyfile(seed, var)
        with log.open("xb") as stream, VM(stream, raw, var, cpu) as vm:
            vm.wait_for(SECURE, 120)
            vm.wait_for(b"OPERtur read-only boot recovery.", 120)
            vm.wait_for(prompt, 40)

            def expect(command, marker):
                vm.send(command + b"\r")
                vm.wait_for(marker, 45)
                vm.wait_for(prompt, 40)

            expect(b"version", b"OPERtur/TRY1 OS")
            expect(b"meminfo", b"Memory Usage:")
            expect(b"disks", b"nvme0p2")
            expect(b"mount nvme0p2", b"Unavailable in read-only boot recovery.")
            expect(b"version > /file", b"Unavailable in read-only boot recovery.")
            expect(b"log", b"End of boot log.")
            vm.send(b"poweroff\r")
            vm.wait_for(b"System poweroff.", 45)
            assert vm.process.wait(timeout=15) == 0
        data = log.read_bytes()
        assert b"KERNEL PANIC" not in data and b"Started native PID 1" not in data
        assert checksum(raw) == before, "read-only recovery changed the disk"
        print(f"PASS {cpu} vCPU: missing root diagnostics, write commands refused, disk hash unchanged", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    test(parser.parse_args().out.resolve())
