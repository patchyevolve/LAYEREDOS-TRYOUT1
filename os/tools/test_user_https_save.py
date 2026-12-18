#!/usr/bin/env python3
"""Authenticated no-clobber HTTPS file output in disposable Secure Boot guests."""
import argparse
from http.server import BaseHTTPRequestHandler
from pathlib import Path
import secrets
import shutil
import subprocess
import tempfile
from threading import Thread

import mk_uefi_disk
from mk_login_db import build_database
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import SFS_MAGIC_OWNERS, build_boot_sfs
from os_guest_repo import ADDRESS, HOST, PORT, TLSRepo, openssl, profile
from stage8_init_image import native_init_seed
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM
from test_stage8_default_console import USER, command

BODY = b"verified HTTPS file body"
OLD = b"existing file must survive"


class SaveFixture(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path not in ("/whole", "/short", "/missing"):
            self.send_error(400)
            return
        self.send_response(404 if self.path == "/missing" else 200)
        self.send_header("Content-Length", str(len(BODY) + (20 if self.path == "/short" else 0)))
        self.end_headers()
        self.wfile.write(BODY)
        self.server.requests.append(self.path)


def test(build, out, client, login):
    out.mkdir(mode=0o700)
    cert, seed = out / "vm.pem", out / "seed.json"
    unsigned, signed = out / "unsigned.efi", out / "signed.efi"
    root, template = out / "fixture.sfs", out / "fixture.raw"
    password = secrets.token_hex(20).encode()
    with tempfile.TemporaryDirectory(dir=out) as private:
        secret = Path(private)
        keys = secret / "https"
        profile(keys)
        openssl("req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                "-subj", "/CN=OPERtur separate untrusted CA/",
                "-addext", "basicConstraints=critical,CA:TRUE",
                "-keyout", secret / "other.key", "-out", secret / "other.pem")
        key = secret / "vm.key"
        openssl("req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                "-subj", "/CN=OPERtur disposable HTTPS output test/", "-keyout", key, "-out", cert)
        der = openssl("x509", "-in", cert, "-outform", "der")
        store_with_test_certificate(OVMF / "vars.secboot.json", der, seed)
        files = native_init_seed(build, recovery_only=True)
        files.update({
            "init.login": b"required\n", "login-console.elf": login.read_bytes(),
            "etc/opertu-login.db": build_database((("alice", 1001, 1002, password),)),
            "https-get.elf": client.read_bytes(), "qa-ca.pem": (keys / "ca.pem").read_bytes(),
            "qa-other.pem": (secret / "other.pem").read_bytes(), "home/alice/existing.txt": OLD,
        })
        build_boot_sfs(build, root, files, total_blocks=12288, format_magic=SFS_MAGIC_OWNERS,
                       directories={"home/alice": (1001, 1002, 0o700),
                                    "home/alice/shared": (1001, 1002, 0o777)},
                       file_modes={"etc/opertu-login.db": 0o600})
        native_loader(build / "kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, template, None, signed_efi=signed)

        with TLSRepo({}, keys / "server.pem", keys / "server.key", handler=SaveFixture) as server:
            server.requests = []
            thread = Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                for cpus in (1, 16):
                    disk, variables = out / f"vm-{cpus}.raw", out / f"vm-{cpus}.json"
                    subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, disk], check=True)

                    def start(boot):
                        shutil.copyfile(seed, variables)
                        log = (out / f"vm-{cpus}-{boot}.log").open("xb")
                        try:
                            return VM(log, disk, variables, cpus, repository_port=server.server_port)
                        except BaseException:
                            log.close()
                            raise

                    def ready(vm):
                        vm.wait_for(SECURE, 160)
                        vm.wait_for(b"[DHCP] Configuration complete", 160)
                        vm.wait_for(b"login: ", 160)
                        vm.send(b"alice\r")
                        vm.wait_for(b"Password: ", 35)
                        vm.send(password + b"\r")
                        vm.wait_for(USER, 140)
                        command(vm, b"id", b"uid=1001 gid=1002")

                    def fetch(vm, name, path, expected, *, host=HOST, ca="/qa-ca.pem"):
                        text = f'run /https-get.elf --output "{name}" -p {PORT} --peer4 {ADDRESS} {host} {path} {ca}'
                        command(vm, text.encode(), expected)

                    offset = len(server.requests)
                    with start("write") as vm, vm.log:
                        ready(vm)
                        fetch(vm, "saved file", "/whole", f"HTTPS saved {len(BODY)} bytes".encode())
                        command(vm, b'cat "saved file"', b"\r\n" + BODY + b"\r\n")
                        fetch(vm, "existing.txt", "/whole", b"refusing overwrite")
                        command(vm, b"cat existing.txt", b"\r\n" + OLD + b"\r\n")
                        fetch(vm, "saved file", "/whole", b"refusing overwrite")
                        fetch(vm, "bad-host", "/whole", b"HTTPS failed:", host="wrong.opertur-os.test")
                        fetch(vm, "bad-ca", "/whole", b"HTTPS failed:", ca="/qa-other.pem")
                        fetch(vm, "missing-ca", "/whole", b"No trusted CA file", ca="/missing-ca.pem")
                        fetch(vm, "short-body", "/short", b"HTTPS failed:")
                        fetch(vm, "not-found", "/missing", b"HTTPS failed:")
                        for absent in (b"bad-host", b"bad-ca", b"missing-ca", b"short-body", b"not-found"):
                            command(vm, b"ls " + absent, b"ls: cannot access path")
                        command(vm, b"cd shared", b"cd shared")
                        fetch(vm, "shared-copy", "/whole", b"directory you own that others cannot modify")
                        command(vm, b"ls shared-copy", b"ls: cannot access path")
                        command(vm, b"cd", b"cd")
                        fetch(vm, "../../out", "/whole", b"directory you own that others cannot modify")
                        vm.send(b"ls -a\r")
                        listing = vm.wait_for(USER, 35)
                        assert b".output-" not in listing and b"\r\nsaved file\r\n" in listing, listing
                        vm.cut()
                        vm.process.wait(15)
                    assert server.requests[offset:] == ["/whole", "/short", "/missing"], server.requests
                    with start("cold") as vm, vm.log:
                        ready(vm)
                        command(vm, b'cat "saved file"', b"\r\n" + BODY + b"\r\n")
                        command(vm, b"cat existing.txt", b"\r\n" + OLD + b"\r\n")
                        vm.cut()
                        vm.process.wait(15)
                    for boot in ("write", "cold"):
                        serial = (out / f"vm-{cpus}-{boot}.log").read_bytes()
                        assert password not in serial and b"KERNEL PANIC" not in serial
                    print(f"PASS {cpus} vCPU: normal user, trusted save, no overwrite, failures, cold persistence",
                          flush=True)
            finally:
                server.shutdown()
                thread.join(6)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--client", type=Path, required=True)
    parser.add_argument("--login", type=Path, required=True)
    args = parser.parse_args()
    test(Path("build").resolve(), args.out.resolve(), args.client.resolve(), args.login.resolve())
