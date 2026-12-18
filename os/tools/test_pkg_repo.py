#!/usr/bin/env python3
"""Offline loopback HTTPS repository and disposable OPERtur VM acceptance gate."""
import argparse
from hashlib import sha256
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import os
import shlex
import shutil
import socket
import ssl
import subprocess
from threading import Thread
import time

from mk_bios_iso import build
from mksfs import build_boot_sfs
from test_bios_iso import Guest
from test_pkg_signed import DOMAIN, openssl, ustar

HOST = "opertur-repo.test"
ADDR = "10.0.2.100"
PORT = 8443
INDEX_DOMAIN = b"OPERtur-INDEX-SIGN-v1\n"
OVMF = Path("/usr/share/edk2/ovmf")


def create_credentials(out):
    def quiet(*args, **kwargs):
        return openssl(*args, stderr=subprocess.DEVNULL, **kwargs)

    ca, key, pub = (out / n for n in ("ca.pem", "ca.key", "publisher.key"))
    quiet("req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes", "-sha256",
          "-days", "3", "-subj", "/CN=OPERtur disposable repo root",
          "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign",
          "-keyout", key, "-out", ca)
    contexts = {}
    for name, subject in (("valid", HOST), ("wrong-cert", "wrong-repo.test")):
        priv, req, cert, ext = (out / f"{name}.{x}" for x in ("key", "csr", "pem", "ext"))
        ext.write_text(f"subjectAltName=DNS:{subject}\nextendedKeyUsage=serverAuth\n")
        quiet("req", "-new", "-newkey", "rsa:2048", "-nodes", "-subj", f"/CN={subject}",
              "-keyout", priv, "-out", req)
        quiet("x509", "-req", "-in", req, "-CA", ca, "-CAkey", key,
              "-CAcreateserial", "-days", "2", "-extfile", ext, "-out", cert)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = ssl.TLSVersion.TLSv1_3
        ctx.load_cert_chain(cert, priv)
        contexts[name] = ctx
    quiet("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:3072", "-out", pub)
    der = quiet("rsa", "-in", pub, "-RSAPublicKey_out", "-outform", "DER")
    ca_der = quiet("x509", "-in", ca, "-outform", "DER")

    def sign(domain, blob):
        return quiet("dgst", "-sha256", "-sign", pub, "-sigopt", "rsa_padding_mode:pss",
                     "-sigopt", "rsa_mgf1_md:sha256", "-sigopt", "rsa_pss_saltlen:digest",
                     input=domain + blob)

    demo = ustar("demo", [("data/payload", b"OPERtur repository payload\n")])
    large = ustar("demo", [("data/payload", b"OPERtur repository payload\n" +
                           (b"fixture byte stream " * 79 + b"\n") * 52)])
    assert len(large) > 65536
    mismatch = ustar("other", [("data/payload", b"Metadata mismatch fixture\n")])
    now = int(time.time())
    expires = now + 86400
    indexed = {}
    for name, revision, end, package in (
        ("normal", 10, expires, demo),
        ("expired", 10, now - 60, demo),
        ("future", 10, now + 9 * 86400, demo),
        ("floor", 9, expires, demo),
        ("wrong-meta", 11, expires, mismatch),
        ("latest", 12, expires, large),
        ("conflict", 12, expires + 60, large),
    ):
        body = (f"OPERTUR-INDEX-1\nrevision={revision}\nexpires={end}\n"
                f"demo 1.0 {len(package)} {sha256(package).hexdigest()}\n").encode()
        indexed[name] = body, sign(INDEX_DOMAIN, body)
    bad = indexed["normal"][0] + indexed["normal"][0].splitlines(keepends=True)[-1]
    indexed["duplicate"] = bad, sign(INDEX_DOMAIN, bad)
    signatures = {package: sign(DOMAIN, package) for package in (demo, mismatch, large)}
    cfg = (
        f"OPERTUR-REPO-1\nhost={HOST}\nport={PORT}\npeer={ADDR}\nca=/repo-ca.der\n"
        f"ca-sha256={sha256(ca_der).hexdigest()}\nkey=publisher\n"
        f"key-sha256={sha256(der).hexdigest()}\nfloor=10\n"
    ).encode()
    return contexts, indexed, signatures, demo, mismatch, large, cfg, ca_der, der


class Fixture(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, data):
        self.contexts, self.indexes, self.signatures, self.demo, self.mismatch, self.large = data[:6]
        self.mode = "normal"
        self.requests = []
        self.dropped_once = False
        self.command_repo = None
        super().__init__(("127.0.0.1", 0), Handler)

    def get_request(self):
        sock, address = super().get_request()
        sock.settimeout(12)
        ctx = self.contexts["wrong-cert" if self.mode == "wrong-cert" else "valid"]
        try:
            return ctx.wrap_socket(sock, server_side=True), address
        except (ssl.SSLError, OSError):
            sock.close()
            raise


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, *_):
        pass

    def do_GET(self):
        server, mode = self.server, self.server.mode
        server.requests.append((mode, self.path, self.headers.get("Host")))
        if mode in ("command", "command-interrupted"):
            body = server.command_repo.get(self.path)
            if body is None:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            if mode == "command-interrupted" and self.path == "/repo/tree-1.0.pkg":
                self.wfile.write(body[:len(body)//2])
                self.connection.shutdown(socket.SHUT_RDWR)
            else:
                self.wfile.write(body)
            return
        label = "latest" if mode == "transient" else mode if mode in server.indexes else "normal"
        index, index_sig = server.indexes[label]
        payload = (server.mismatch if mode == "wrong-meta" else
                   server.large if mode in ("latest", "conflict") else server.demo)
        if self.path == "/repo/index":
            body = index
        elif self.path == "/repo/index.sig":
            if mode == "transient" and not server.dropped_once:
                server.dropped_once = True
                self.connection.shutdown(socket.SHUT_RDWR)
                return
            body = index_sig if mode != "bad-index" else bytes(len(index_sig))
        elif self.path == "/repo/demo-1.0.pkg":
            if mode == "redirect":
                self.send_response(302)
                self.send_header("Location", f"https://{HOST}:{PORT}/repo/should-not-follow")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            if mode == "missing-length":
                self.send_response(200)
                self.end_headers()
                self.wfile.write(payload)
                return
            body = payload if mode != "tamper" else payload[:-1] + b"X"
        elif self.path == "/repo/demo-1.0.sig":
            body = server.signatures[payload] if mode != "bad-package-signature" else bytes(384)
        else:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if mode == "truncate" and self.path.endswith(".pkg"):
            self.wfile.write(body[:len(body)//2])
            return
        self.wfile.write(body)


def run(iso, out, cpus, server, pin, disk_mib=128, tree_only=False):
    disk, var, launcher = (out / n for n in ("disk.raw", "vars.fd", "qemu"))
    with disk.open("xb") as stream:
        stream.truncate(disk_mib * 1024**2)

    def guest(log, media=None):
        shutil.copyfile(OVMF / "OVMF_VARS.fd", var)
        remote = server.server_address[1]
        # Loopback-only host fixture. No Internet or LAN egress from this guest.
        # A cmd guestfwd opens a fresh host stream for each TLS session.
        rule = f"user,id=repo,restrict=on,guestfwd=tcp:{ADDR}:{PORT}-cmd:nc 127.0.0.1 {remote}"
        net = f"-netdev {shlex.quote(rule)} -device e1000,netdev=repo"
        exe = shlex.quote(os.getenv("QEMU", "qemu-system-x86_64"))
        launcher.write_text(f'#!/bin/sh\nexec {exe} "$@" -smp {cpus} -cpu qemu64,+rdrand '
                            f'-rtc base=utc,clock=host {"" if media else net}\n')
        launcher.chmod(0o700)
        return Guest(log, str(launcher), disk, media, nvme=True,
                     nvme_serial="opertur-install", firmware=(OVMF / "OVMF_CODE.fd", var),
                     memory=1024 if cpus == 16 else 512, stay_on_shutdown=False,
                     accel="tcg,thread=multi")

    def cmd(g, text, expected):
        g.send(text.encode() + b"\r")
        result = g.wait_for(b"OS> ", 120)
        assert expected in result, (text, result[-2500:])
        return result

    def repo(g, mode, expected, *, config_pin=None, name="demo"):
        server.mode = mode
        print(f"repository case: {mode}", flush=True)
        suffix = " " + config_pin if config_pin else ""
        command = f"run /pkg.elf install {name}{suffix}"
        # A per-connection SLiRP fixture occasionally loses a response after
        # the client's own retry. Do not count a transport failure as a
        # semantic rejection; recover the fixture and obtain the exact result.
        for _ in range(3):
            g.send(command.encode() + b"\r")
            result = g.wait_for(b"OS> ", 120)
            if expected in result:
                return result
            if (mode in ("transient", "command-interrupted", "truncate", "wrong-cert") or
                    b"result=-27648 certificate_flags=0" not in result):
                break
            print(f"fixture transport interrupted in {mode}; rechecking expected outcome", flush=True)
        raise AssertionError((command, expected, result[-2500:]))

    def empty(g):
        ls = cmd(g, "ls -a /packages", b"  ..  (directory)")
        # Kernel TCP logs may arrive before or between the prompt/listing
        # lines. Check the entries, not offsets in the asynchronous transcript.
        entries = [line for line in ls.splitlines() if line.startswith(b"  ")]
        assert entries == [b"  .  (directory)", b"  ..  (directory)"], ls

    def native(g):
        cmd(g, "tree --help", b"Unknown command: tree")
        repo(g, "command-interrupted", b"HTTPS or response rejected", name="tree")
        cmd(g, "tree --help", b"Unknown command: tree")
        absent = cmd(g, "ls -a /packages", b"  ..  (directory)")
        assert b"tree" not in absent, absent
        count = sum(mode == "command-interrupted" and path == "/repo/tree-1.0.pkg"
                    for mode, path, _ in server.requests)
        assert count == 2, count
        print("PASS interrupted native app download creates no runnable command or package files", flush=True)
        repo(g, "command", b"PKG: installed tree 1.0", name="tree")
        repo(g, "command", b"PKG: not installed", name="tree")
        cmd(g, "tree --help", b"Usage: tree [-L 1..12] [directory]")
        cmd(g, "mkdir /wood", b"mkdir /wood")
        cmd(g, "mkdir /wood/branch", b"mkdir /wood/branch")
        cmd(g, "touch /wood/branch/leaf", b"touch")
        cmd(g, "ln -s /wood /wood/loop", b"ln:")
        shallow = cmd(g, "tree -L 1 /wood", b"|-- branch/")
        assert b"leaf" not in shallow and b"|-- loop@" in shallow, shallow
        deep = cmd(g, "tree -L 2 /wood", b"    |-- leaf")
        assert deep.count(b"|-- branch/") == 1 and b"|-- loop@" in deep, deep
        cmd(g, "cd /wood", b"cd /wood")
        cmd(g, "tree -L 1", b"|-- branch/")
        cmd(g, "tree > /should-not-exist", b"without pipes or redirection")
        cmd(g, "ls /should-not-exist", b"not found")
        print("PASS signed native tree installs and runs by name, honors cwd/depth and does not follow symlinks", flush=True)

    with (out / "install.log").open("wb") as log, guest(log, iso) as g:
        g.wait_for(b"The highlighted entry", 120)
        g.send(b"n")
        g.wait_for(b"Type exactly INSTALL UEFI nvme0", 150)
        g.send(b"INSTALL UEFI nvme0\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO", 360)
    for boot in ((1, 3) if tree_only else range(1, 4 if server.command_repo else 3)):
        with (out / f"boot-{boot}.log").open("wb") as log, guest(log) as g:
            bootlog = g.wait_for(b"[DHCP] Configuration complete", 190)
            if cpus == 16:
                assert b"[SMP] 15/15 AP(s) online" in bootlog
            g.wait_for(b"Try version or help.", 130)
            g.send(b"echo REPO_GATE_READY\r")
            g.wait_for(b"\r\nREPO_GATE_READY\r\n", 45)
            g.wait_for(b"OS> ", 45)
            if boot == 1:
                cmd(g, "mkdir /packages", b"mkdir /packages")
                cmd(g, "mkdir /pkg-keys", b"mkdir /pkg-keys")
                cmd(g, "cp /publisher.der /pkg-keys/publisher.der", b"cp:")
                if tree_only:
                    cmd(g, f"run /pkg.elf repo-trust {pin}", b"configuration fingerprint enrolled")
                    native(g)
                else:
                    count = len(server.requests)
                    repo(g, "normal", b"no enrolled repository config fingerprint")
                    repo(g, "normal", b"config fingerprint mismatch", config_pin="0"*64)
                    cmd(g, "run /pkg.elf repo-trust " + "0"*64, b"config fingerprint mismatch")
                    cmd(g, f"run /pkg.elf repo-trust {pin}", b"configuration fingerprint enrolled")
                    cmd(g, f"run /pkg.elf repo-trust {pin}", b"already enrolled")
                    assert len(server.requests) == count
                    for mode, expected in (
                        ("wrong-cert", b"certificate_flags=4"),
                        ("bad-index", b"index signature rejected"),
                        ("expired", b"index expired or outside freshness window"),
                        ("future", b"index expired or outside freshness window"),
                        ("floor", b"below configured revision floor"),
                        ("duplicate", b"malformed signed repository index"),
                        ("redirect", b"HTTPS or response rejected"),
                        ("missing-length", b"HTTPS or response rejected"),
                        ("truncate", b"HTTPS or response rejected"),
                        ("tamper", b"downloaded package digest mismatch"),
                        ("bad-package-signature", b"downloaded package signature rejected"),
                        ("wrong-meta", b"package metadata does not match verified index"),
                    ):
                        repo(g, mode, expected)
                        empty(g)
                    print("PASS untrusted TLS, pinned config, signed index, HTTP framing and rejected downloads", flush=True)
                    repo(g, "latest", b"PKG: installed demo 1.0")
                    cmd(g, "head -n 1 /packages/demo", b"OPERtur repository payload")
                    repo(g, "latest", b"PKG: not installed")
                    transient = repo(g, "transient", b"package not present in verified index", name="absent")
                    assert b"retrying one interrupted HTTPS GET" in transient
                    assert sum(mode == "transient" and path == "/repo/index.sig"
                               for mode, path, _ in server.requests) == 2
                    print("PASS one bounded retry recovered an interrupted authenticated GET", flush=True)
                    print("PASS verified HTTPS package install larger than 64 KiB and no-overwrite", flush=True)
            elif boot == 2:
                cmd(g, "head -n 1 /packages/demo", b"OPERtur repository payload")
                cmd(g, "run /pkg.elf info demo", b"PKG: installed demo 1.0")
                repo(g, "normal", b"index rollback or conflicting revision")
                repo(g, "conflict", b"index rollback or conflicting revision")
                cmd(g, "run /pkg.elf list", b"PKG: 1 verified package(s)")
                print("PASS cold-boot package persistence and durable index rollback/equivocation rejection", flush=True)
                if server.command_repo:
                    native(g)
            else:
                cmd(g, "tree -L 2 /wood", b"    |-- leaf")
                cmd(g, "run /pkg.elf info tree", b"PKG: installed tree 1.0")
                cmd(g, "run /pkg.elf remove tree", b"PKG: removed tree")
                cmd(g, "tree --help", b"Unknown command: tree")
                cmd(g, "run /pkg.elf list", b"PKG: 0 verified package(s)" if tree_only
                    else b"PKG: 1 verified package(s)")
                print("PASS native command runs after cold boot and disappears on uninstall", flush=True)
            g.send(b"poweroff\r")
            assert b"[POWER] Block cache synced" in g.wait_for(b"System poweroff.", 90)
            assert g.process.wait(timeout=25) == 0
    assert server.requests and all(host == f"{HOST}:{PORT}" for _, _, host in server.requests)
    assert not any(path.endswith("should-not-follow") for _, path, _ in server.requests)
    print(f"PASS repository HTTPS acceptance on installed UEFI NVMe at {cpus} vCPUs", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pkg", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--tree-only", action="store_true", help="focus on native install and reboot")
    parser.add_argument("--tree", type=Path, help="also install and run the built native tree ELF")
    parser.add_argument("--disk-mib", type=int, choices=(128, 2048), default=128)
    parser.add_argument("--cpus", type=int, choices=(1, 16), default=16)
    a = parser.parse_args()
    if a.tree_only and not a.tree:
        parser.error("--tree-only requires --tree")
    if not shutil.which("nc"):
        parser.error("nc (netcat) is required for isolated repository acceptance")
    pkg, out = a.pkg.resolve(), a.out.resolve()
    out.mkdir()
    tree = a.tree.resolve() if a.tree else None
    os.chdir(Path(__file__).resolve().parent.parent)
    # Private host-side fixture keys are never included in the guest image.
    import tempfile
    with tempfile.TemporaryDirectory(prefix="repo-fixture-keys-", dir=out) as keys:
        data = create_credentials(Path(keys))
        cfg, ca, key = data[6:]
        k = Path("build").resolve()
        files = {"pkg.elf": pkg.read_bytes(), "pkg-repo.conf": cfg,
                 "repo-ca.der": ca, "publisher.der": key}
        build_boot_sfs(k, out / "fixture.sfs", files, total_blocks=8192)
        build(k/"kernel.elf", out/"fixture.sfs", out/"fixture.iso", Path("boot/grub.cfg").resolve(),
              uefi_kernel=k/"kernel-uefi.elf")
        with Fixture(data) as server:
            if tree:
                tools = Path("tools").resolve()
                archive = Path(keys) / "tree.pkg"
                root = Path(keys) / "command-webroot"
                subprocess.run(["python3", "-B", tools / "make_command_pkg.py",
                                "tree", "1.0", tree, archive], check=True)
                subprocess.run(["python3", "-B", tools / "make_pkg_repo.py", "--key",
                                Path(keys) / "publisher.key", "--revision", "13", "--expires",
                                str(int(time.time()) + 86400), "--out", root, archive], check=True)
                server.command_repo = {"/repo/" + f.name: f.read_bytes() for f in (root/"repo").iterdir()}
            worker = Thread(target=server.serve_forever, daemon=True)
            worker.start()
            try:
                run(out / "fixture.iso", out, a.cpus, server, sha256(cfg).hexdigest(), a.disk_mib, a.tree_only)
            finally:
                server.shutdown()


if __name__ == "__main__":
    main()
