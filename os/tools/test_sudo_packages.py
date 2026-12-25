#!/usr/bin/env python3
"""Prove scoped sudo with a temporary signed HTTPS repository in a sealed VM."""
import argparse
from hashlib import sha256
from pathlib import Path
import secrets
import shutil
import subprocess
import tempfile
from threading import Thread
import time

import mk_uefi_disk
from mk_login_db import build_database
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import SFS_MAGIC_OWNERS, build_boot_sfs
from stage8_init_image import native_init_seed
from test_pkg_repo import Fixture, create_credentials
from test_pkg_signed import openssl
from test_pkg_system_install import make_pkg
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM
from test_regular_user_image import USER, command, check, BOOT_ID


def run(out, pkg, sudo, login, accel):
    out.mkdir(mode=0o700)
    boot_id = BOOT_ID.read_text()
    build = Path("build").resolve()
    owner, regular, wrong = (secrets.token_hex(24).encode() for _ in range(3))
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        t = Path(tmp)
        data = create_credentials(t)
        package = t / "demo.pkg"
        package.write_bytes(make_pkg("sudo-demo", "1.0",
            [("app", "/usr/bin/sudo-demo", (build / "hello-dyn.elf").read_bytes())]))
        repo = t / "repo"
        subprocess.run(["python3", "-B", "tools/make_pkg_repo.py", "--key", str(t / "publisher.key"),
                        "--revision", "10", "--expires", str(int(time.time()) + 3600),
                        "--out", str(repo), str(package)], check=True)
        cfg, ca, pub = data[6:]
        seed, root, disk, unsigned, signed = (out / name for name in
            ("vars-template.json", "root.sfs", "test.raw", "unsigned.efi", "signed.efi"))
        key, cert = t / "vm.key", t / "vm.pem"
        openssl("req", "-newkey", "rsa:2048", "-x509", "-nodes", "-days", "1",
                "-subj", "/CN=OPERtur disposable sudo fixture/", "-keyout", key,
                "-out", cert, stderr=subprocess.DEVNULL)
        store_with_test_certificate(OVMF / "vars.secboot.json",
            openssl("x509", "-in", cert, "-outform", "der"), seed)
        files = native_init_seed(build, recovery_only=True)
        files.update({"init.login": b"required\n", "init.sudo": b"required\n",
                      "etc/opertu-first-boot": b"owner-v1\n",
                      "etc/opertu-login.db": build_database((
                          ("owner", 1000, 1000, owner), ("guest", 2001, 2002, regular))),
                      "login-console.elf": login.read_bytes(), "sudo.elf": sudo.read_bytes(),
                      "pkg.elf": pkg.read_bytes(), "pkg-repo.conf": cfg,
                      "pkg-repo.pin": sha256(cfg).hexdigest().encode() + b"\n",
                      "pkg-keys/publisher.der": pub, "repo-ca.der": ca,
                      "socket-fd.elf": (build / "socket-fd-c.elf").read_bytes()})
        build_boot_sfs(build, root, files, total_blocks=16384, format_magic=SFS_MAGIC_OWNERS,
                       directories={"home/owner": (1000, 1000, 0o700),
                                    "home/guest": (2001, 2002, 0o700), "packages": (0, 0, 0o755)},
                       file_modes={f: 0o600 for f in ("init.sudo", "etc/opertu-first-boot",
                                                      "etc/opertu-login.db", "pkg-repo.pin")})
        native_loader(build / "kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 256 * 1024**2
        mk_uefi_disk.build_uefi_disk(None, root, disk, None, signed_efi=signed)
        variables, trace = out / "guest.json", out / "guest.log"
        shutil.copyfile(seed, variables)
        server = Fixture(data)
        server.mode = "command"
        server.command_repo = {"/repo/" + f.name: f.read_bytes() for f in (repo / "repo").iterdir()}
        server.requests.clear()
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            with trace.open("xb") as stream, VM(stream, disk, variables, 4, repository_port=server.server_port,
                                                two_node=True, accel=accel) as vm:
                vm.wait_for(SECURE, 160)
                vm.wait_for(b"login: ", 160)
                def authenticate(name, password, uid):
                    vm.send(name + b"\r")
                    vm.wait_for(b"Password: ", 30)
                    vm.send(password + b"\r")
                    vm.wait_for(USER, 150)
                    command(vm, b"id", f"uid={uid} ".encode())
                def leave():
                    vm.send(b"exit\r")
                    check(b"OS> " not in vm.wait_for(b"login: ", 80), "privileged shell exposed")
                authenticate(b"guest", regular, 2001)
                denied = command(vm, b"sudo pkg install sudo-demo", b"this account is not authorized")
                check(b"Owner passphrase:" not in denied and not server.requests, "non-owner reached admin action")
                leave()
                authenticate(b"owner", owner, 1000)
                command(vm, b"run /socket-fd.elf", b"SOCKET FD PASS", 95)
                command(vm, b"sudo /bin/sh", b"Usage: sudo pkg install NAME")
                vm.send(b"sudo pkg install sudo-demo\r")
                vm.wait_for(b"Owner passphrase: ", 35)
                vm.send(wrong + b"\r")
                denied = vm.wait_for(USER, 145)
                check(b"authentication failed" in denied and not server.requests,
                      "incorrect password reached the repo")
                command(vm, b"sudo-demo", b"unknown command")
                vm.send(b"sudo pkg install sudo-demo\r")
                vm.wait_for(b"Owner passphrase: ", 35)
                vm.send(owner + b"\r")
                done = vm.wait_for(USER, 165)
                check(b"sudo: signed package installed" in done, done[-2200:])
                command(vm, b"sudo-demo", b"hello-dyn ALL TESTS PASSED")
                command(vm, b"id", b"uid=1000 gid=1000 euid=1000 egid=1000")
                command(vm, b"run /pkg.elf install sudo-demo", b"requires root")
                leave()
                vm.cut()
                vm.process.wait(20)
            paths = {item[1] for item in server.requests}
            check({"/repo/index", "/repo/index.sig", "/repo/sudo-demo-1.0.pkg"}.issubset(paths),
                  paths)
        finally:
            server.shutdown()
            server.server_close()
            thread.join(6)
        serial = trace.read_bytes()
        check(all(secret not in serial for secret in (owner, regular, wrong)) and
              b"KERNEL PANIC" not in serial and BOOT_ID.read_text() == boot_id,
              "credential echo, guest panic, or host boot changed")
    (out / "pass.txt").write_text("PASS: authenticated scoped sudo installed a signed package; regular shell stayed unprivileged\n")
    print((out / "pass.txt").read_text(), end="", flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("out", "pkg", "sudo", "login"):
        p.add_argument("--" + name, required=True, type=Path)
    p.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    args = p.parse_args()
    run(args.out.resolve(), args.pkg.resolve(), args.sudo.resolve(), args.login.resolve(), args.accel)
