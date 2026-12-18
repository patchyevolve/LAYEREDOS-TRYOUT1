#!/usr/bin/env python3
"""Authorized local HTTPS transport smoke test. Never uses an existing user VM."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import subprocess
import threading
import time

import pexpect
from test_guest_console import recover_pty

from os_guest_repo import TLSRepo, FixtureHandler
from os_update import initialize

p = argparse.ArgumentParser()
p.add_argument("--run", type=Path, required=True)
source = p.add_mutually_exclusive_group(required=True)
source.add_argument("--pristine", type=Path)
source.add_argument("--iso", type=Path)
p.add_argument("--factory-copy", type=Path)
p.add_argument("--digest-client", action="store_true")
p.add_argument("--vars", type=Path, required=True)
p.add_argument("--profile", type=Path, required=True)
p.add_argument("--repo", type=Path, required=True)
p.add_argument("--rev", required=True)
p.add_argument("--replacement", type=Path)
p.add_argument("--cpus", type=int, choices=(1, 16), required=True)
p.add_argument("--rounds", type=int, default=6)
p.add_argument("--mode", choices=("plain", "gates"), default="plain")
p.add_argument("--size", type=int, default=60000)
p.add_argument("--next", dest="next_rev")
a = p.parse_args()
assert re.fullmatch(r"[a-f0-9]{40}", a.rev)
assert 8192 <= a.size < (1024 * 1024 - 64 if a.digest_client else 64000)
a.run.mkdir(mode=0o700)
disk = a.run / "disposable.raw"
pcap = a.run / "guest.pcap"
if a.pristine:
    subprocess.run(["/usr/bin/cp", "--reflink=auto", "--sparse=always", "--", a.pristine, disk], check=True)
    assert disk.stat().st_size == 2*1024**3
else:
    with disk.open("xb") as f:
        f.truncate(2*1024**3)
(a.run/"vars.json").write_bytes(a.vars.read_bytes())
if a.replacement:
    initialize(disk, a.replacement)
assert disk.stat().st_size == 2*1024**3

body_start = b"HTTP-DATA-START:"
body_end = b":HTTP-DATA-END"
raw_body = bytes((94,126)[byte & 1] for byte in hashlib.shake_256(b"valid local HTTPS test").digest(a.size))
wanted = body_start + raw_body + body_end
digest = hashlib.sha256(wanted).hexdigest()

class Burst(FixtureHandler):
    def do_GET(self):
        if self.path.startswith("/bulk/"):
            self.send_response(200)
            self.send_header("Content-Length", str(len(wanted)))
            self.end_headers()
            self.wfile.write(wanted)
            return
        super().do_GET()


def room():
    for _ in range(50):
        avail=int(re.search(r"^MemAvailable:\s+(\d+)",Path("/proc/meminfo").read_text(),re.M)[1])
        psi=float(Path("/proc/pressure/memory").read_text().split()[1].split("=")[1])
        if avail>=6291456 and psi<.2:
            for p in Path("/proc").glob("[0-9]*/comm"):
                try:
                    assert not p.read_text().startswith("qemu-system-"), "An existing VM is active"
                except (FileNotFoundError, PermissionError, ProcessLookupError):
                    pass
            return
        time.sleep(2)
    raise RuntimeError("insufficient host headroom")

def guest(server, log, suffix="", installer=False):
    room()
    argv = [
        "-accel", "tcg,thread=multi", "-machine", "q35,smm=off",
        "-smp", str(a.cpus), "-m", "1024", "-cpu", "qemu64,+rdrand",
        "-display", "none", "-monitor", "none", "-no-reboot",
        "-chardev", "stdio,id=console,mux=on,signal=off", "-serial", "chardev:console",
        "-bios", "/usr/share/edk2/ovmf/OVMF.qemuvars.fd", "-device",
        f"uefi-vars-x64,jsonfile={a.run/'vars.json'},force-secure-boot=on",
        "-drive", f"file={disk},format=raw,cache=directsync,if=none,id=nvme_test",
        "-device", "nvme,serial=opertur-install,mqes=7,drive=nvme_test",
    ]
    if installer:
        argv += ["-nic", "none", "-boot", "d", "-cdrom", str(a.iso)]
    else:
        argv += [
            "-netdev", f"user,id=osrepo,restrict=on,guestfwd=tcp:10.0.2.100:8443-cmd:nc 127.0.0.1 {server.server_port}",
            "-device", "e1000,netdev=osrepo",
            "-object", f"filter-dump,id=dump,netdev=osrepo,file={pcap}{suffix}",
        ]
    g = pexpect.spawn("/usr/bin/qemu-system-x86_64", argv, echo=False, timeout=170)
    g.logfile_read = log
    return g

def send(g, line):
    assert Path(os.readlink(f"/proc/{g.pid}/exe")).name == "qemu-system-x86_64"
    g.send(line+b"\r")

def ready(g, rev, trial=False):
    g.expect_exact(b"native UEFI (Secure Boot enforced by loader)")
    g.expect_exact(b"[BOOT] Source revision: "+rev.encode())
    if a.cpus>1:
        g.expect_exact(b"[SMP] 15/15 AP(s) online")
    g.expect_exact(b"ready as PID 1")
    if trial:
        g.expect_exact(b"Native PID 1 confirmed trial; new slot active.")
    choice=g.expect_exact([b"USER> ",b"OS> ",pexpect.TIMEOUT],timeout=8)
    if choice==0:
        send(g,b"recovery")
        g.expect_exact(b"Recovery console restored.",timeout=45)
        g.expect_exact(b"OS> ",timeout=45)
    for _ in range(3):
        send(g,b"echo BULK_TEST_READY")
        try:
            g.expect(rb"\r+\nBULK_TEST_READY\r+\n",timeout=10)
            recover_pty(g, 25)
            return
        except pexpect.TIMEOUT:
            pass
    raise RuntimeError("No guest prompt")

def command(g,line,timeout=100):
    send(g,line)
    g.expect_exact(b"OS> ",timeout=timeout)
    return g.before

def shutdown(g):
    send(g,b"poweroff")
    g.expect_exact(b"System poweroff.")
    g.expect(pexpect.EOF,timeout=20)
    g.close()
    assert g.exitstatus==0

bad=0
with TLSRepo(a.repo,a.profile/"server.pem",a.profile/"server.key",handler=Burst) as server:
    threading.Thread(target=server.serve_forever,daemon=True).start()
    if a.iso:
        with (a.run/"install.log").open("wb") as log, guest(server,log,installer=True) as g:
            g.expect_exact(b"native UEFI (Secure Boot enforced by loader)")
            g.expect_exact(b"Type exactly INSTALL UEFI nvme0", timeout=170)
            send(g,b"INSTALL UEFI nvme0")
            g.expect_exact(b"Installation complete. Power off",timeout=440)
            assert Path(os.readlink(f"/proc/{g.pid}/exe")).name == "qemu-system-x86_64"
            g.send(b"\x01x")
            g.expect(pexpect.EOF,timeout=20)
            g.close()
            assert g.exitstatus==0
        print("PASS signed installer completed on a new disposable NVMe disk",flush=True)
    if a.factory_copy:
        with a.factory_copy.open("xb"):
            pass
        subprocess.run(["/usr/bin/cp", "--reflink=auto", "--sparse=always", "--", disk, a.factory_copy], check=True)
    with (a.run/"guest.log").open("wb") as log, guest(server,log) as g:
        ready(g,a.rev)
        for i in range(a.rounds):
            t=time.monotonic()
            extra = " --sha256" if a.digest_client else ""
            out=command(g, f"run /https-get.elf{extra} -p 8443 --peer4 10.0.2.100 opertur-os.test /bulk/{i} /os-update-ca.der".encode())
            begin=out.find(body_start)
            end=out.find(body_end,begin+len(body_start)) if begin>=0 else -1
            if a.digest_client:
                found = re.search(rb"HTTPS body SHA-256 ([a-f0-9]{64}) \((\d+) bytes\)",out)
                got = found[1].decode() if found and int(found[2]) == len(wanted) else ""
            elif begin>=0 and end>=0:
                payload=out[begin+len(body_start):end]
                picked=bytes(c for c in payload if c in (94,126))
                got=hashlib.sha256(body_start+picked+body_end).hexdigest()
            else:
                got=""
            if got != digest:
                print(f"FAIL bulk {i}: {out[-700:]!r}",flush=True)
                bad+=1
            else:
                print(f"PASS bulk {i}: {a.size} bytes SHA-256 {got}, {time.monotonic()-t:.3f}s",flush=True)
        if a.mode=="gates":
            assert not bad
            pin=(a.profile/"CONFIG_SHA256").read_text().strip().encode()
            assert re.fullmatch(rb"[0-9a-f]{64}",pin)
            before=command(g,b"writefile /transport-proof NET_DATA")
            assert b"writefile: ok" in before
            # Distinct application package gate where a signed package repo is supplied.
            pinfile=a.profile/"QA_PACKAGE_PIN"
            if pinfile.exists():
                pkgpin=pinfile.read_text().strip().encode()
                assert re.fullmatch(rb"[a-f0-9]{64}",pkgpin)
                command(g,b"mkdir /packages")
                command(g,b"mkdir /pkg-keys")
                assert b"cp:" in command(g,b"cp /pkg-publisher.der /pkg-keys/publisher.der")
                assert b"configuration fingerprint enrolled" in command(g,b"run /pkg.elf repo-trust "+pkgpin)
                result=command(g,b"run /pkg.elf install tree",timeout=180)
                assert b"PKG: installed tree 1.0" in result,result[-4000:]
                assert b"Usage: tree" in command(g,b"tree --help")
                print("PASS signed native tree installed and ran over unpaced HTTPS",flush=True)
            out=command(g,b"run /os-update.elf "+pin,timeout=160)
            assert b"staged; reboot when ready for one trial" in out,out[-4000:]
            print("PASS signed guest update staged over unpaced HTTPS",flush=True)
        shutdown(g)
    if a.mode=="gates":
        assert a.next_rev
        with (a.run/"trial.log").open("wb") as log, guest(server,log,".trial") as g:
            ready(g,a.next_rev,trial=True)
            assert b"NET_DATA" in command(g,b"cat /transport-proof")
            assert b"hello-dyn ALL TESTS PASSED" in command(g,b"run /hello-dyn.elf")
            if (a.profile/"QA_PACKAGE_PIN").exists():
                assert b"Usage: tree" in command(g,b"tree --help")
            shutdown(g)
        print("PASS trial promoted, preserved file and app",flush=True)
print(f"SUMMARY {a.cpus} vCPU: {a.rounds-bad}/{a.rounds} unpaced checksum matches",flush=True)
raise SystemExit(bool(bad))
