#!/usr/bin/env python3
"""Verify guest-only outbound HTTPS and fail-closed response handling."""
import argparse
from contextlib import contextmanager
from hashlib import sha256
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import threading
import time

import pexpect
from test_guest_console import recover_pty
from os_guest_repo import FixtureHandler, TLSRepo

PUBLIC = (
    ("www.rfc-editor.org", "/rfc/rfc9112.txt"),
    ("www.iana.org", "/assignments/ipv6-address-space/ipv6-address-space.txt"),
)
GOOD = b"OPERtur authenticated interruption test control\n" * 211

p = argparse.ArgumentParser()
p.add_argument("--run", type=Path, required=True)
images = p.add_mutually_exclusive_group(required=True)
images.add_argument("--pristine", type=Path)
images.add_argument("--iso", type=Path)
p.add_argument("--fixture", type=Path, required=True)
p.add_argument("--kit", type=Path, required=True)
p.add_argument("--launch", type=Path, required=True)
a = p.parse_args()
a.run.mkdir(mode=0o700)
a.run = a.run.resolve()
a.kit = a.kit.resolve()
launcher = a.launch.resolve()
rev = (a.kit/"SOURCE_REVISION").read_text().strip()
assert re.fullmatch(r"[a-f0-9]{40}", rev)
for name in ("SOURCE_REVISION", "trusted-vars.json"):
    shutil.copy2(a.kit/name, a.run/name)
shutil.copy2(launcher, a.run/"launch.sh")
disk = a.run/"secure-test-nvme.raw"
assert not disk.exists()
if a.pristine:
    subprocess.run(["/usr/bin/cp", "--reflink=auto", "--sparse=always", "--", a.pristine, disk], check=True)
else:
    name = f"opertur-secure-install-{rev}.iso"
    assert a.iso.name == name
    (a.run/name).symlink_to(a.iso.resolve())
boot_id = Path("/proc/sys/kernel/random/boot_id").read_text()

def host_digest(host, path):
    body = subprocess.check_output(
        ["/usr/bin/curl","--noproxy","*","--http1.0","--ipv4","--silent","--show-error",
         "--fail","--max-time","16","--max-filesize","1048576","--proto","=https",
         "--header","Accept-Encoding: identity",f"https://{host}{path}"], timeout=18)
    assert 0 < len(body) <= 1024*1024
    return sha256(body).hexdigest(), len(body)

def room():
    for _ in range(50):
        mem = int(re.search(r"^MemAvailable:\s+(\d+)", Path("/proc/meminfo").read_text(), re.M)[1])
        psi = float(Path("/proc/pressure/memory").read_text().split()[1].split("=")[1])
        if mem >= 6291456 and psi < .2:
            for f in Path("/proc").glob("[0-9]*/comm"):
                try:
                    assert not f.read_text().startswith("qemu-system-"), "Existing QEMU VM is active"
                except (FileNotFoundError, PermissionError, ProcessLookupError):
                    pass
            return
        time.sleep(2)
    raise RuntimeError("Insufficient host headroom")

def transmit(g, command):
    if Path(os.readlink(f"/proc/{g.pid}/exe")).name != "qemu-system-x86_64":
        raise RuntimeError("Refusing to send guest input to a non-QEMU process")
    g.send(command + b"\r")

def ready(g):
    g.expect_exact(b"native UEFI (Secure Boot enforced by loader)")
    g.expect_exact(b"[BOOT] Source revision: " + rev.encode())
    g.expect_exact(b"[SMP] 15/15 AP(s) online")
    g.expect_exact(b"ready as PID 1")
    for _ in range(3):
        transmit(g,b"echo WAN_FIXTURE_READY")
        try:
            g.expect(rb"\r+\nWAN_FIXTURE_READY\r+\n",timeout=13)
            recover_pty(g, 25)
            return
        except pexpect.TIMEOUT:
            pass
    raise RuntimeError("Guest prompt did not confirm input")

def command(g, line):
    transmit(g, line)
    g.expect_exact(b"OS> ",timeout=110)
    return g.before

@contextmanager
def vm(mode, logname, port=None):
    room()
    env = dict(os.environ)
    env.pop("OPERTUR_REPO_HOST_PORT", None)
    if port is not None:
        env["OPERTUR_REPO_HOST_PORT"] = str(port)
    with (a.run/logname).open("wb") as log, pexpect.spawn(
        "/usr/bin/bash", ["launch.sh",mode], cwd=str(a.run), env=env, echo=False, timeout=155
    ) as g:
        g.logfile_read = log
        if mode == "online":
            g.expect_exact(b"Online mode: outbound IPv4 NAT; no inbound forwarding.")
        if mode == "install":
            yield g
            return
        ready(g)
        yield g
        transmit(g,b"poweroff")
        g.expect_exact(b"System poweroff.",timeout=90)
        g.expect(pexpect.EOF,timeout=25)
        g.close()
        assert g.exitstatus == 0

def expect_hash(result, wanted):
    m = re.search(rb"HTTPS body SHA-256 ([a-f0-9]{64}) \((\d+) bytes\)", result)
    if not m or (m[1].decode(),int(m[2])) != wanted:
        raise AssertionError((wanted,result[-2200:]))

class Transport(FixtureHandler):
    def do_GET(self):
        if self.path == "/repo/index":
            body = (self.server.repo/"index").read_bytes()
        elif self.path in ("/complete","/interrupted","/authenticated-close","/bare-eof"):
            body = GOOD
        else:
            self.send_error(404)
            return
        self.send_response(200)
        if self.path in ("/complete","/interrupted"):
            self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.path in ("/interrupted","/bare-eof"):
            self.wfile.write(body[:300])
            self.connection.shutdown(socket.SHUT_RDWR)
        else:
            self.wfile.write(body)
            if self.path != "/complete":
                # Send a real TLS close_notify; a simple TCP EOF is not enough.
                self.connection.unwrap().close()


if a.iso:
    with vm("install","install.log") as g:
        g.expect_exact(b"native UEFI (Secure Boot enforced by loader)")
        g.expect_exact(b"Type exactly INSTALL UEFI nvme0",timeout=180)
        transmit(g,b"INSTALL UEFI nvme0")
        g.expect_exact(b"Installation complete. Power off",timeout=450)
        assert Path(os.readlink(f"/proc/{g.pid}/exe")).name == "qemu-system-x86_64"
        g.send(b"\x01x")
        g.expect(pexpect.EOF,timeout=30)
        g.close()
        assert g.exitstatus == 0
    print("PASS fresh signed installer on the disposable disk",flush=True)
assert disk.stat().st_size == 2*1024**3
original_disk = disk.stat().st_ino

reference = {key: host_digest(*key) for key in PUBLIC}
for (host,path), (fingerprint,n) in reference.items():
    print("HOST reference",host+path,n,fingerprint,flush=True)

with vm("online","public.log") as g:
    for cycle in range(2):
        for host,path in PUBLIC:
            result=command(g,f"run /https-get.elf --sha256 {host} {path}".encode())
            expect_hash(result,reference[host,path])
            print(f"PASS public IPv4 DNS+HTTPS {host}{path} attempt {cycle+1} {reference[host,path][1]} bytes",
                  flush=True)
    host,path=PUBLIC[0]
    result=command(g,f"run /https-get.elf --sha256 {host} {path} /os-update-ca.der".encode())
    flags=re.search(rb"HTTPS failed:.*certificate_flags=([a-fA-F0-9]+)",result)
    assert flags and int(flags[1],16)!=0 and b"HTTPS body SHA-256" not in result,result[-2600:]
    print("PASS public server not trusted by the unrelated test CA; no body accepted",flush=True)

with TLSRepo(a.fixture/"repo",a.fixture/"server.pem",a.fixture/"server.key",handler=Transport) as server:
    threading.Thread(target=server.serve_forever,daemon=True).start()
    with vm("boot","negative.log",port=server.server_port) as g:
        base=b"run /https-get.elf --sha256 -p 8443 --peer4 10.0.2.100 "
        ca=b" /os-update-ca.der"
        result=command(g,base+b"opertur-os.test /complete"+ca)
        expect_hash(result,(sha256(GOOD).hexdigest(),len(GOOD)))
        wrong=command(g,base+b"wrong-name.test /complete"+ca)
        flags=re.search(rb"HTTPS failed:.*certificate_flags=([a-fA-F0-9]+)",wrong)
        assert flags and int(flags[1],16)&4 and b"HTTPS body SHA-256" not in wrong,wrong[-2600:]
        print("PASS hostname mismatch rejected against the otherwise trusted test certificate",flush=True)
        trusted_close=command(g,base+b"opertur-os.test /authenticated-close"+ca)
        expect_hash(trusted_close,(sha256(GOOD).hexdigest(),len(GOOD)))
        print("PASS public-download parser accepts authenticated TLS close framing",flush=True)
        for path in (b"/interrupted", b"/bare-eof"):
            short=command(g,base+b"opertur-os.test "+path+ca)
            assert b"HTTPS failed:" in short and b"HTTPS body SHA-256" not in short,short[-2600:]
        print("PASS short fixed body and bare-EOF close body rejected without a checksum",flush=True)
        control=command(g,base+b"opertur-os.test /complete"+ca)
        expect_hash(control,(sha256(GOOD).hexdigest(),len(GOOD)))
        print("PASS complete follow-up request after a controlled interruption",flush=True)
        # Repository mode must remain stricter than the public download mode.
        pkgpin=(a.fixture/"QA_PACKAGE_PIN").read_text().strip().encode()
        assert re.fullmatch(rb"[0-9a-f]{64}",pkgpin)
        command(g,b"mkdir /packages")
        command(g,b"mkdir /pkg-keys")
        assert b"cp:" in command(g,b"cp /pkg-publisher.der /pkg-keys/publisher.der")
        assert b"configuration fingerprint enrolled" in command(g,b"run /pkg.elf repo-trust "+pkgpin)
        strict=command(g,b"run /pkg.elf install tree")
        assert b"repository HTTPS or response rejected" in strict and b"installed tree" not in strict,strict[-2400:]
        print("PASS signed repository rejected a close-delimited index even with TLS close_notify",flush=True)
assert disk.stat().st_ino == original_disk
assert boot_id == Path("/proc/sys/kernel/random/boot_id").read_text()
print("PASS Fedora boot session unchanged; only the disposable disk was used",flush=True)
