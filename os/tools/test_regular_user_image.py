#!/usr/bin/env python3
"""Install the private signed profile and verify real non-admin sessions."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import secrets
import shutil
import subprocess
import tempfile
import unittest

from mk_login_db import build_database
from regular_user_image import provision
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM

ROOT = Path(__file__).resolve().parents[1]
USER = b"USER> "
BOOT_ID = Path("/proc/sys/kernel/random/boot_id")
HOST = "www.iana.org"
PAGE = "/assignments/ipv6-address-space/ipv6-address-space.txt"


def check(ok, message):
    if not ok:
        raise RuntimeError(message)


def command(guest, line, marker, timeout=45):
    guest.send(line + b"\r")
    output = guest.wait_for(USER, timeout)
    check(marker in output, (line, output[-1400:]))
    return output


class ProfileTest(unittest.TestCase):
    def test_private_record_and_owned_home(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            binary, db = root / "login", root / "database"
            binary.write_bytes(b"\x7fELF")
            value = build_database((("alice", 1001, 1002, b"fixture-test-only-secret"),))
            db.write_bytes(value)
            db.chmod(0o600)
            files, options = provision(db, binary)
            self.assertEqual(files["etc/opertu-login.db"], value)
            self.assertEqual(options["directories"], {"home/alice": (1001, 1002, 0o700)})
            self.assertEqual(options["file_modes"]["etc/opertu-login.db"], 0o600)
            db.chmod(0o644)
            with self.assertRaises(ValueError):
                provision(db, binary)
            db.chmod(0o600)
            db.write_bytes(value + value[8:])
            with self.assertRaises(ValueError):
                provision(db, binary)
            alias = root / "alias"
            alias.symlink_to(db)
            with self.assertRaises(OSError):
                provision(alias, binary)


def integration(out, revision, archive, ca, first_boot=False, accel='tcg', sudo=False):
    check(re.fullmatch(r"[a-f0-9]{40}", revision), "Expected committed source SHA")
    out.mkdir(mode=0o700)
    boot_id = BOOT_ID.read_text()
    alice, bob = (secrets.token_hex(24).encode() for _ in range(2))
    db = out / "login.db"
    if not first_boot:
        with os.fdopen(os.open(db, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as stream:
            stream.write(build_database((("alice", 1001, 1002, alice), ("bob", 2001, 2002, bob))))
    cert, key, seed = (out / n for n in ("vm.pem", "vm.key", "vars-template.json"))
    image = out / "image"
    image.mkdir(mode=0o700)
    try:
        subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes", "-sha256",
                        "-days", "3", "-subj", "/CN=OPERtur disposable regular-user fixture/",
                        "-keyout", str(key), "-out", str(cert)], check=True, stderr=subprocess.DEVNULL)
        store_with_test_certificate(OVMF / "vars.secboot.json", subprocess.check_output(
            ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)
        env = {"PATH": os.environ["PATH"], "HOME": str(out), "LC_ALL": "C", "BUILD": "release",
               "OPERTUR_AB_LAYOUT": "1", "OPERTUR_UEFI_CERT": str(cert), "OPERTUR_UEFI_KEY": str(key)}
        if first_boot:
            env["OPERTUR_FIRST_BOOT_SETUP"] = "1"
            if sudo:
                env["OPERTUR_ENABLE_SUDO"] = "1"
        else:
            env["OPERTUR_LOGIN_DB"] = str(db)
        print("Building private signed login installer", flush=True)
        with (out / "build.log").open("xb") as log:
            subprocess.run(["bash", str(ROOT / "tools/build_network_iso.sh"), str(image),
                            revision, str(archive), str(ca)], env=env, stdout=log,
                           stderr=subprocess.STDOUT, timeout=600, check=True)
    finally:
        key.unlink(missing_ok=True)
        db.unlink(missing_ok=True)
    iso = image / f"opertur-secure-install-{revision}.iso"
    check(iso.is_file() and not list(image.glob("opertur-network-*.iso")),
          "Expected signed-only output for the private login image")
    disk = out / "disk.raw"
    with disk.open("xb") as stream:
        stream.truncate(256 * 1024**2)
    disk_inode = disk.stat().st_ino
    def guest(label, media=None):
        variables = out / f"{label}.json"
        shutil.copyfile(seed, variables)
        return VM((out / f"{label}.log").open("xb"), disk, variables, 4, media,
                  public_ipv4=media is None, two_node=True, accel="tcg" if media else accel)
    with guest("install", iso) as vm, vm.log:
        vm.wait_for(SECURE, 150)
        prompt, installer = vm.wait_for_any(
            (b"Type exactly INSTALL UEFI nvme0", b"Nothing written."), 150)
        check(prompt.startswith(b"Type exactly") and revision.encode() in installer,
              "Installer refused target or wrong revision reported")
        vm.send(b"INSTALL UEFI nvme0\r")
        vm.wait_for(b"Installation complete. Power off, remove the ISO", 300)
    subprocess.run(["sfdisk", "--verify", str(disk)], check=True)
    print("Installed private profile. Checking real accounts and public HTTPS.", flush=True)
    host = subprocess.check_output(["curl", "--noproxy", "*", "--ipv4", "--http1.0", "--silent",
        "--show-error", "--fail", "--max-time", "25", "--max-filesize", "16384",
        "--proto", "=https", "-H", "Accept-Encoding: identity", f"https://{HOST}{PAGE}"], timeout=30)
    check(0 < len(host) <= 16384, "Invalid reference HTTPS body")
    body = b"\r\n".join(host.splitlines())
    expected = revision.encode()

    def login(vm, name, password, uid, gid):
        vm.send(name + b"\r")
        vm.wait_for(b"Password: ", 35)
        vm.send(password + b"\r")
        vm.wait_for(USER, 120)
        command(vm, b"id", f"uid={uid} gid={gid} euid={uid} egid={gid}".encode())
        command(vm, b"pwd", b"\r\n/home/" + name + b"\r\n")

    def logout(vm):
        vm.send(b"exit\r")
        text = vm.wait_for(b"login: ", 80)
        check(b"OS> " not in text, "Logout exposed privileged recovery")

    def ready(vm, setup=False):
        vm.wait_for(SECURE, 160)
        seen = vm.wait_for(b"Choose username: " if setup else b"login: ", 150)
        if not setup:
            check(b"OPERtur first boot:" not in seen, "Setup restarted after a committed account")
        check(expected in seen and b"mounting" in seen and b"nvme0p2" in seen
              and b"INIT: ready as PID 1" in seen and b"[NUMA] 2 node(s)" in seen
              and b"[ACPI] SLIT: node 0: 10 24 node 1: 24 10" in seen
              and all(f"CPU {cpu} -> node {cpu//2}".encode() in seen for cpu in range(4)),
              "Expected installed root, four vCPUs across two NUMA nodes and login-required boot")

    with guest("write") as vm, vm.log:
        ready(vm, first_boot)
        if first_boot:
            vm.send(b"alice\r")
            vm.wait_for(b"Choose passphrase: ", 35)
            vm.send(alice + b"\r")
            vm.wait_for(b"Confirm passphrase: ", 35)
            vm.send(bob + b"\r")
            vm.wait_for(b"Passphrases must match", 35)
            vm.wait_for(b"Choose username: ", 35)
            vm.send(b"alice\r")
            vm.wait_for(b"Choose passphrase: ", 35)
            vm.send(alice + b"\r")
            vm.wait_for(b"Confirm passphrase: ", 35)
            vm.send(alice + b"\r")
            vm.wait_for(b"Owner account saved.", 150)
            vm.wait_for(b"login: ", 35)
        vm.send(b"alice\r")
        vm.wait_for(b"Password: ", 35)
        vm.send(secrets.token_hex(24).encode() + b"\r")
        vm.wait_for(b"Login incorrect.", 120)
        vm.wait_for(b"login: ", 35)
        login(vm, b"alice", alice, *( (1000, 1000) if first_boot else (1001, 1002) ))
        command(vm, b"recovery", b"unknown command")
        if sudo:
            command(vm, b"sudo /bin/sh", b"Usage: sudo pkg install NAME")
        command(vm, b"mkdir drafts", b"mkdir drafts")
        command(vm, b"touch drafts/local-note", b"touch drafts/local-note")
        command(vm, b"ls drafts", b"\r\nlocal-note\r\n")
        command(vm, b"run /hello-dyn.elf", b"hello-dyn ALL TESTS PASSED")
        command(vm, f"run /https-get.elf --output download.txt {HOST} {PAGE}".encode(),
                f"HTTPS saved {len(host)} bytes".encode(), 120)
        command(vm, b"cat download.txt", body)
        logout(vm)
        if not first_boot:
            login(vm, b"bob", bob, 2001, 2002)
            command(vm, b"ls /home/alice/download.txt", b"cannot access")
            logout(vm)
        vm.cut()
        vm.process.wait(20)
    print("Signed install, masked login, home access and public HTTPS passed. Rebooting disk.", flush=True)
    with guest("cold") as vm, vm.log:
        ready(vm)
        login(vm, b"alice", alice, *( (1000, 1000) if first_boot else (1001, 1002) ))
        command(vm, b"ls drafts", b"\r\nlocal-note\r\n")
        command(vm, b"cat download.txt", body)
        logout(vm)
        vm.cut()
        vm.process.wait(20)
    for label in ("write", "cold"):
        log = (out / f"{label}.log").read_bytes()
        check(alice not in log and bob not in log and b"KERNEL PANIC" not in log,
              "Passphrase exposed or guest panic detected")
    check(BOOT_ID.read_text() == boot_id and disk.stat().st_ino == disk_inode,
          "Host boot ID or disposable disk identity changed")
    with (out / "result.txt").open("x") as stream:
        proof = "on-device owner setup and rejected mismatched passphrases" if first_boot else "two non-admin accounts and home isolation"
        stream.write(f"{revision}\n{hashlib.sha256(host).hexdigest()} {len(host)} bytes\n"
                     f"PASS: signed fresh install, {proof}, denied invalid login, two virtual NUMA nodes,"
                     " explicit ELF, public HTTPS save, logout locked, cold-boot persistence\n")
    print((out / "result.txt").read_text(), end="", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--unit", action="store_true")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--revision")
    parser.add_argument("--mbedtls", type=Path)
    parser.add_argument("--ca", type=Path)
    parser.add_argument("--first-boot", action="store_true")
    parser.add_argument("--sudo", action="store_true")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    args = parser.parse_args()
    if args.sudo and not args.first_boot:
        parser.error("--sudo requires --first-boot")
    if args.unit:
        unittest.main(argv=[__file__])
    elif not (args.out and args.revision and args.mbedtls and args.ca):
        parser.error("provide --out, --revision, --mbedtls and --ca (or --unit)")
    else:
        integration(args.out.absolute(), args.revision, args.mbedtls.resolve(strict=True),
                    args.ca.resolve(strict=True), args.first_boot, args.accel, args.sudo)
