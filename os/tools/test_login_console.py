#!/usr/bin/env python3
"""Real masked credentials and account isolation on disposable Secure Boot media."""
import argparse
from pathlib import Path
import secrets
import shutil
import subprocess
import time

import mk_uefi_disk
from mk_login_db import build_database
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import SFS_MAGIC_OWNERS, build_boot_sfs
from stage8_init_image import native_init_seed
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM

USER = b"USER> "


def test(login, out):
    out.mkdir()
    key, cert, seed = (out / n for n in ("vm.key", "vm.pem", "vars.json"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "1", "-sha256", "-subj", "/CN=OPERtur login fixture/",
                    "-keyout", str(key), "-out", str(cert)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    store_with_test_certificate(OVMF / "vars.secboot.json", subprocess.check_output(
        ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)
    build = Path("build").resolve()
    alice, bob, wrong = (secrets.token_hex(20).encode() for _ in range(3))
    root, disk = out / "root.sfs", out / "accounts.raw"
    files = native_init_seed(build, recovery_only=True)
    probe = (build / "hello-dyn.elf").read_bytes()
    files.update({
        "copy-fixture/source.bin": bytes((i * 73 + 19) & 255 for i in range(32771)),
        "copy-fixture/empty": b"",
        "open-check/write-only": b"",
        "open-check/read-write": b"unchanged",
        "bin/hello-lookup": probe,
        "bin/not-executable": probe,
        "usr/bin/writable-lookup": probe,
        "home/alice/local-lookup": probe,
        "init.login": b"required\n",
        "login-console.elf": login.read_bytes(),
        "login-session-probe.elf": (build / "login-session-probe-c.elf").read_bytes(),
        "etc/opertu-login.db": build_database((
            ("alice", 1001, 1002, alice), ("bob", 2001, 2002, bob))),
    })
    build_boot_sfs(build, root, files, total_blocks=8192, format_magic=SFS_MAGIC_OWNERS,
                   directories={"home/alice": (1001, 1002, 0o700),
                                "home/bob": (2001, 2002, 0o700),
                                "usr/bin": (0, 0, 0o777)},
                   file_modes={"etc/opertu-login.db": 0o600,
                               "open-check/write-only": 0o222,
                               "open-check/read-write": 0o666,
                               "bin/hello-lookup": 0o555,
                               "bin/not-executable": 0o444,
                               "usr/bin/writable-lookup": 0o555,
                               "home/alice/local-lookup": 0o555})
    try:
        unsigned, signed = out / "unsigned.efi", out / "signed.efi"
        native_loader(build / "kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, disk, None, signed_efi=signed)
    finally:
        key.unlink()

    def session(label, cpus, accounts, check_saved=False, linger=False):
        var, log = out / f"{label}.json", out / f"{label}.log"
        shutil.copyfile(seed, var)
        latencies = []
        with log.open("xb") as stream, VM(stream, disk, var, cpus) as vm:
            vm.wait_for(SECURE, 120)
            vm.wait_for(b"login: ", 150)
            for account, password, bad_user, bad_pass in accounts:
                if bad_user is not None:
                    vm.send(bad_user + b"\r")
                    vm.wait_for(b"Password: ", 30)
                    vm.send(bad_pass + b"\r")
                    denied = vm.wait_for(b"Login incorrect.", 120)
                    assert USER not in denied and bad_pass not in denied
                    vm.wait_for(b"login: ", 30)
                vm.send(account + b"\r")
                vm.wait_for(b"Password: ", 30)
                started = time.monotonic()
                vm.send(password + b"\r")
                vm.wait_for(USER, 120)
                latencies.append(round(time.monotonic() - started, 1))
                vm.send(b"\x1b[Ahistory\r")
                initial_history = vm.wait_for(USER, 40)
                assert b"\r\nhistory: empty\r\n" in initial_history, initial_history[-1500:]
                uid, gid = (1001, 1002) if account == b"alice" else (2001, 2002)
                vm.send(b"id\r")
                assert f"uid={uid} gid={gid} euid={uid} egid={gid}".encode() in vm.wait_for(USER, 30)
                if not linger:
                    vm.send(b"net status\r")
                    network = vm.wait_for(USER, 35)
                    assert b"IPv4: " in network and b"IPv4: unavailable" not in network, network
                    assert b"lo: up mtu=1500 mac=00:00:00:00:00:00" in network, network
                    vm.send(b"resolve service.test\r")
                    assert b"no address found or no DNS server configured" in vm.wait_for(USER, 35)
                    vm.send(b"hello-lookup proof\r")
                    launched = vm.wait_for(USER, 50)
                    assert b"argv[0] = hello-lookup" in launched
                    assert b"argv[1] = proof" in launched
                    assert b"hello-dyn ALL TESTS PASSED" in launched
                    for rejected in (b"not-executable", b"local-lookup", b"writable-lookup", b"../bin/hello-lookup"):
                        vm.send(rejected + b"\r")
                        assert b"unknown command" in vm.wait_for(USER, 30)
                if label == "account-switch":
                    vm.send(b"mkdir drafts\r")
                    assert b"cannot create" not in vm.wait_for(USER, 30)
                    vm.send(b"cd drafts\r")
                    assert b"cannot enter" not in vm.wait_for(USER, 30)
                    vm.send(b"touch -- -note\r")
                    assert b"cannot create" not in vm.wait_for(USER, 30)
                    vm.send(b"ls\r")
                    assert b"\r\n-note\r\n" in vm.wait_for(USER, 30)
                    vm.send(b"cd\r")
                    assert b"cannot enter" not in vm.wait_for(USER, 30)

                if not linger and not check_saved:
                    cases = (
                        (b'cp /copy-fixture/source.bin "copied data.bin"', b'copied data.bin'),
                        (b'ls "copied data.bin"', b'\r\ncopied data.bin\r\n'),
                        (b'cp /copy-fixture/empty "copied data.bin"', b'refusing overwrite'),
                        (b'cp /copy-fixture/empty empty-copy', b'empty-copy'),
                        (b'ls empty-copy', b'\r\nempty-copy\r\n'),
                        (b'cp /copy-fixture reject-dir', b'source must be an accessible regular file'),
                        (b'cp /dev/null reject-device', b'source must be an accessible regular file'),
                        (b'cp /open-check/write-only denied-copy', b'cannot open source'),
                        (b'cp /copy-fixture/empty ../escape', b'use a destination filename'),
                        (b'ls denied-copy', b'ls: cannot access path'),
                    )
                    for line, expected in cases:
                        vm.send(line + b"\r")
                        seen = vm.wait_for(USER, 40)
                        assert expected in seen, (line, seen[-2000:])
                    vm.send(b"ls -a\r")
                    assert b".output-" not in vm.wait_for(USER, 30)
                if label == "account-switch":
                    cases = (
                        (b'touch -- -old reserved', b'touch -- -old reserved'),
                        (b'mv -- -old reserved', b'refusing overwrite'),
                        (b'mv -- -old "renamed note"', b'mv -- -old "renamed note"'),
                        (b'ls "renamed note"', b'\r\nrenamed note\r\n'),
                        (b'ls -- -old', b'ls: cannot access path'),
                        (b'mv "renamed note" ../bad', b'use regular-file names'),
                        (b'mv drafts not-a-dir', b'use regular-file names'),
                        (b'cd /open-check', b'cd /open-check'),
                        (b'mv read-write denied', b'requires a writable directory you own'),
                        (b'cd', b'cd'),
                    )
                    for line, expected in cases:
                        vm.send(line + b"\r")
                        seen = vm.wait_for(USER, 45)
                        assert expected in seen, (line, seen[-2000:])
                arg = b" linger" if linger else b""
                vm.send(b"run /login-session-probe.elf " + account + arg + b"\r")
                output = vm.wait_for(USER, 45)
                assert b"OPEN ACCESS PASS" in output, output[-1500:]
                if not linger:
                    assert b"COPY CONTENT PASS" in output, output[-1500:]
                    vm.send(b"cp rm-link rejected-link\r")
                    assert b"source must be an accessible regular file" in vm.wait_for(USER, 30)
                assert b"AUTH SESSION PASS " + account in output, output[-1500:]
                if not linger:
                    vm.send(b"rmdir rm-link\r")
                    assert b"rmdir: cannot remove rm-link" in vm.wait_for(USER, 30)
                    vm.send(b"rm rm-link\r")
                    assert b"cannot remove" not in vm.wait_for(USER, 30)
                    vm.send(b"ls rm-link\r")
                    assert b"ls: cannot access path" in vm.wait_for(USER, 30)
                    vm.send(b"cat /open-check/read-write\r")
                    assert b"\r\nunchanged\r\n" in vm.wait_for(USER, 30)
                if label == "account-switch":
                    for line in (b'mkdir "remove folder"', b'touch "remove folder/-entry"'):
                        vm.send(line + b"\r")
                        assert b"cannot create" not in vm.wait_for(USER, 30)
                    cases = (
                        (b'rm "remove folder"', b'rm: cannot remove remove folder'),
                        (b'rmdir "remove folder"', b'rmdir: cannot remove remove folder'),
                        (b'rmdir "remove folder/-entry"', b'rmdir: cannot remove remove folder/-entry'),
                        (b'rm "remove folder/-entry" -r', b'Usage: rm'),
                        (b'ls "remove folder"', b'\r\n-entry\r\n'),
                        (b'cd "remove folder"', b'cd "remove folder"'),
                        (b'rm -- -entry', b'rm -- -entry'),
                        (b'ls -- -entry', b'ls: cannot access path'),
                        (b'cd', b'cd'),
                        (b'rmdir "remove folder/"', b'rmdir "remove folder/"'),
                        (b'ls "remove folder"', b'ls: cannot access path'),
                        (b'rm /open-check/read-write', b'rm: cannot remove /open-check/read-write'),
                    )
                    for line, expected in cases:
                        vm.send(line + b"\r")
                        seen = vm.wait_for(USER, 30)
                        assert expected in seen, (line, seen[-2000:])
                if check_saved:
                    vm.send(b'ls "remove folder"\r')
                    assert b"ls: cannot access path" in vm.wait_for(USER, 30)
                    vm.send(b'ls "renamed note"\r')
                    assert b"\r\nrenamed note\r\n" in vm.wait_for(USER, 30)
                    vm.send(b'ls -- -old\r')
                    assert b"ls: cannot access path" in vm.wait_for(USER, 30)
                    vm.send(b"ls drafts\r")
                    assert b"\r\n-note\r\n" in vm.wait_for(USER, 30)
                    vm.send(b"touch saved\r")
                    assert b"cannot create" not in vm.wait_for(USER, 30)
                    vm.send(b"cat saved\r")
                    assert b"alice-home-persisted" in vm.wait_for(USER, 30)
                vm.send(b"exit\r")
                if linger:
                    output = vm.wait_for(b"privileged console remains locked.", 120)
                    assert b"login: " not in output and USER not in output, output[-1500:]
                    vm.wait_for(b"OS> ", 20)
                    vm.send(b"poweroff\r")
                    vm.wait_for(b"System poweroff.", 45)
                    assert vm.process.wait(timeout=15) == 0
                else:
                    output = vm.wait_for(b"login: ", 80)
                    assert b"OS> " not in output, output[-1500:]
            if not linger:
                # End only this disposable guest after it returns to login.
                # The disk uses directsync; verify the home on the next cold boot.
                vm.cut()
                vm.process.wait(timeout=15)
        data = log.read_bytes()
        assert all(secret not in data for secret in (alice, bob, wrong)), "password echoed"
        print(f"PASS {label}: login times {latencies}s; credentials isolated, input masked", flush=True)

    session("account-switch", 1, ((b"alice", alice, b"alice", wrong),
                                 (b"bob", bob, b"unknown", bob)))
    session("alice-cold", 16, ((b"alice", alice, None, None),), check_saved=True)
    session("lingering-child", 1, ((b"alice", alice, None, None),), linger=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("login", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    test(args.login.resolve(), args.out.resolve())
