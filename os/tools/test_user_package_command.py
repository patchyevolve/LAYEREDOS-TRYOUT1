#!/usr/bin/env python3
"""Launch a signed system package by name from USER> on disposable disks."""
import argparse
from hashlib import sha256
from pathlib import Path
import shutil
import subprocess
import tempfile

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import SFS_MAGIC_OWNERS, build_boot_sfs
from stage8_init_image import native_init_seed
from test_pkg_signed import DOMAIN, openssl
from test_pkg_system_install import make_pkg
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM
from test_stage8_default_console import USER, command, poweroff


def test(build, out, pkg):
    out.mkdir(mode=0o700)
    cert, seed = out / "vm.pem", out / "seed.json"
    unsigned, signed = out / "unsigned.efi", out / "signed.efi"
    root, template = out / "root.sfs", out / "fixture.raw"
    with tempfile.TemporaryDirectory(dir=out) as secret:
        key, publisher = Path(secret) / "vm.key", Path(secret) / "pkg.key"
        openssl("req", "-newkey", "rsa:2048", "-x509", "-nodes", "-days", "1",
                "-subj", "/CN=OPERtur disposable command fixture/", "-keyout", key,
                "-out", cert, stderr=subprocess.DEVNULL)
        store_with_test_certificate(OVMF / "vars.secboot.json",
                                    openssl("x509", "-in", cert, "-outform", "der"), seed)
        openssl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:3072",
                "-out", publisher, stderr=subprocess.DEVNULL)
        pub = openssl("rsa", "-in", publisher, "-RSAPublicKey_out", "-outform", "DER",
                      stderr=subprocess.DEVNULL)
        elf = out / "system-app.elf"
        subprocess.run(["strip", "--strip-debug", "-o", str(elf),
                        str(build / "hello-c.elf")], check=True)
        archive = make_pkg("lookup-demo", "1.0",
                           [("app", "/usr/bin/lookup-demo", elf.read_bytes())])
        signature = openssl("dgst", "-sha256", "-sign", publisher,
                            "-sigopt", "rsa_padding_mode:pss", "-sigopt",
                            "rsa_pss_saltlen:digest", "-sigopt", "rsa_mgf1_md:sha256",
                            input=DOMAIN + archive)
        files = native_init_seed(build)
        files.update({"pkg.elf": pkg.read_bytes(),
                      "pkg-keys/publisher.der": pub, "demo.pkg": archive,
                      "demo.sig": signature, "local-copy": elf.read_bytes()})
        build_boot_sfs(build, root, files, total_blocks=16384,
                       format_magic=SFS_MAGIC_OWNERS,
                       file_modes={"local-copy": 0o555})
        native_loader(build / "kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, template, None, signed_efi=signed)

    pin = sha256(pub).hexdigest().encode()
    for cpus in (1, 16):
        disk, variables = out / f"vm-{cpus}.raw", out / f"vm-{cpus}.json"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, disk],
                       check=True)
        shutil.copyfile(seed, variables)
        log = out / f"vm-{cpus}.log"
        with log.open("xb") as stream, VM(stream, disk, variables, cpus) as vm:
            vm.wait_for(SECURE, 160)
            vm.wait_for(USER, 160)
            command(vm, b"lookup-demo", b"unknown command")
            command(vm, b"local-copy", b"unknown command")
            command(vm, b"mkdir /packages", b"mkdir /packages")
            command(vm, b"run /pkg.elf install-signed /demo.pkg /demo.sig publisher " + pin,
                    b"installed system package lookup-demo")
            command(vm, b"lookup-demo more", b"argv[0]=lookup-demo")
            command(vm, b"run /usr/bin/lookup-demo", b"=== ALL TESTS PASSED ===")
            command(vm, b"run /pkg.elf remove lookup-demo", b"removed system package lookup-demo")
            command(vm, b"lookup-demo", b"unknown command")
            poweroff(vm)
        assert b"KERNEL PANIC" not in log.read_bytes()
        print(f"PASS {cpus} vCPU: signed package launched by name, removal invalidated lookup", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--pkg", type=Path, required=True,
                        help="maintained-crypto signed-package guest binary")
    args = parser.parse_args()
    test(Path("build").resolve(), args.out.resolve(), args.pkg.resolve())
