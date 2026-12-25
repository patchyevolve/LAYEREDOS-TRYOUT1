#!/usr/bin/env python3
"""Disposable QEMU-only acceptance test for the signed in-guest updater."""
import argparse
import contextlib
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import struct
import threading
import time

import pexpect
from test_guest_console import recover_pty

from os_guest_repo import FixtureHandler, TLSRepo, manifest, write_body
from os_update import ESP_START, META, SLOT, STABLE, ARMED, state, raw_read

p = argparse.ArgumentParser()
p.add_argument("--work", type=Path, required=True)
p.add_argument("--iso", type=Path, required=True)
p.add_argument("--vars", type=Path, required=True)
p.add_argument("--repo", type=Path, required=True)
p.add_argument("--profile", type=Path, required=True)
p.add_argument("--a", required=True)
p.add_argument("--b", required=True)
p.add_argument("--release",type=int,default=6)
p.add_argument("--cpus",type=int,choices=(1,16),default=16)
p.add_argument("--recovery-only", action="store_true", help="image intentionally omits the native console")
p.add_argument("--resume", action="store_true")
p.add_argument("--smoke-only", action="store_true")
p.add_argument("--cap-check-only", action="store_true")
p.add_argument("--after-rejections", action="store_true")
a = p.parse_args()
if not 1<=a.release<=999999 or not all(re.fullmatch(r"[0-9a-f]{40}",rev) for rev in (a.a,a.b)):
    p.error("provide a positive release number and the exact old and new Git revisions")
here = Path(__file__).resolve().parent
a.work=a.work.resolve()
a.work.mkdir(exist_ok=True)
test_disk = a.work / "secure-test-nvme.raw"
pristine = a.work / "pristine.raw"
image = (a.repo / f"os-{a.release}.efi").read_bytes()
pin = (a.profile / "CONFIG_SHA256").read_text().strip().encode()
assert len(pin) == 64
fixture = b"OPER_IN_GUEST_UPDATE_PRESERVES_FILES"
stage_ok=f"release {a.release} staged; reboot when ready for one trial".encode()


class Handler(FixtureHandler):
    def do_GET(self):
        name = self.path.removeprefix("/repo/")
        if name not in {"os-current.manifest", "os-current.sig"} and not re.fullmatch(rf"os-{a.release}-\d{{3}}\.part", name):
            self.send_error(404)
            return
        data = (self.server.repo / name).read_bytes()
        mode = self.server.mode
        if mode == "expired" and name.startswith("os-current."):
            body, sig = self.server.expired
            data = sig if name.endswith(".sig") else body
        if mode == "bad-signature" and name.endswith(".sig"):
            data = bytes(len(data))
        if mode == "tamper" and name == f"os-{a.release}-000.part":
            data = data[:-1] + bytes([data[-1] ^ 1])
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if mode == "truncate" and name == f"os-{a.release}-000.part":
            write_body(self.wfile, data[:len(data)//3])
            with contextlib.suppress(OSError):
                self.connection.shutdown(socket.SHUT_RDWR)
        else:
            write_body(self.wfile, data)


def mem_ready():
    for _ in range(45):
        ram = int(re.search(r"^MemAvailable:\s+(\d+)", Path("/proc/meminfo").read_text(), re.M)[1])
        psi = float(Path("/proc/pressure/memory").read_text().split()[1].split("=")[1])
        if ram >= 6291456 and psi < .2:
            return
        time.sleep(2)
    raise RuntimeError("not enough host memory headroom")


def qemu_pid(proc):
    try:
        exe=Path(os.readlink(proc/"exe")).name
        args=(proc/"cmdline").read_bytes().split(b"\0")
        return exe=="qemu-system-x86_64" and args
    except OSError:
        return False


class QemuChild(pexpect.spawn):
    def verify(self):
        proc=Path("/proc")/str(self.pid)
        args=qemu_pid(proc)
        disk="file="+str(test_disk.resolve())+",format=raw,cache=directsync,if=none,id=nvme_test"
        variables="uefi-vars-x64,jsonfile="+str(a.work.resolve()/"secure-test-vars.json")+",force-secure-boot=on"
        if not args or disk.encode() not in args or variables.encode() not in args:
            raise RuntimeError("refusing input or a signal to anything other than the disposable child QEMU")

    def send(self,data):
        self.verify()
        return super().send(data)

    def stop_guest(self,signal_number):
        fd=os.pidfd_open(self.pid)
        try:
            self.verify()
            signal.pidfd_send_signal(fd,signal_number)
        finally:
            os.close(fd)


@contextlib.contextmanager
def guest(server, label, mode="boot"):
    mem_ready()
    if any(qemu_pid(p) for p in Path("/proc").iterdir() if p.name.isdigit()):
        raise RuntimeError("another QEMU is already running; refusing to start a second guest")
    with (a.work / (label + ".log")).open("wb") as log, QemuChild(
        "/usr/bin/bash", ["launch.sh", mode], cwd=a.work,
        env=dict(os.environ, OPERTUR_REPO_HOST_PORT=str(server.server_port), OPERTUR_VM_CPUS=str(a.cpus)),
        timeout=150, echo=False, dimensions=(48, 160),
    ) as g:
        g.logfile_read = log
        yield g


def expect(g, text, timeout=120):
    g.expect_exact(text, timeout=timeout)


def prompt(g):
    expect(g, b"OS> ", 50)


def command(g, arg, expected, timeout=130):
    g.send(arg + b"\r")
    expect(g, expected, timeout)
    prompt(g)


def ready(g, rev, trial=False, flag=None):
    if flag:
        expect(g, flag)
    expect(g, b"native UEFI (Secure Boot enforced by loader)")
    expect(g, b"[BOOT] Source revision: " + rev.encode())
    if a.cpus>1:
        expect(g, f"[SMP] {a.cpus-1}/{a.cpus-1} AP(s) online".encode())
    expect(g, b"Mounted on 'nvme0p2'")
    expect(g, b"Try version or help.")
    expect(g, b"ready as PID 1")
    if trial:
        expect(g, b"Native PID 1 confirmed trial; new slot active.")
    # The early kernel prompt precedes native console acquisition. Do not
    # send input until the intended foreground console has taken ownership.
    if not a.recovery_only:
        expect(g, b"USER> ", 70)
        g.send(b"recovery\r")
        expect(g, b"Recovery console restored.")
        prompt(g)
    for _ in range(3):
        g.send(b"echo UPDATE_PROMPT_READY\r")
        try:
            g.expect(rb"\r+\nUPDATE_PROMPT_READY\r+\n",timeout=12)
            recover_pty(g,25)
            return
        except pexpect.TIMEOUT:
            continue
    raise AssertionError("guest recovery shell did not answer")


def power(g, reboot=False):
    g.send(b"reboot\r" if reboot else b"poweroff\r")
    expect(g, b"System reboot." if reboot else b"System poweroff.")
    expect(g, pexpect.EOF, 25)
    g.close()
    assert g.exitstatus == 0, g.exitstatus


def snapshot():
    with test_disk.open("rb", buffering=0) as f:
        values, record = state(f)
        accepted = struct.unpack_from("<Q", raw_read(f, ESP_START + META[record]), 40)[0]
        return values, accepted


def stage_cmd(pin_arg=pin):
    return b"run /os-update.elf " + pin_arg


def check_files(g):
    command(g, b"cat /update-proof", fixture)
    command(g, b"run /hello-dyn.elf", b"hello-dyn ALL TESTS PASSED")


def install(server):
    shutil.copyfile(here / "run_secure_install_vm.sh", a.work / "launch.sh")
    shutil.copyfile(a.vars, a.work / "trusted-vars.json")
    (a.work / "SOURCE_REVISION").write_text(a.a + "\n")
    iso_name = f"opertur-secure-install-{a.a}.iso"
    (a.work / iso_name).symlink_to(a.iso.resolve())
    with guest(server, "install", "install") as g:
        expect(g, b"native UEFI (Secure Boot enforced by loader)")
        expect(g, b"Type exactly INSTALL UEFI nvme0")
        g.send(b"INSTALL UEFI nvme0\r")
        expect(g, b"Installation complete. Power off", 440)
        g.send(b"\x01x")
        expect(g, pexpect.EOF, 25)
    with guest(server, "initial") as g:
        ready(g, a.a)
        command(g, b"writefile /update-proof " + fixture, b"writefile: ok")
        check_files(g)
        power(g)
    assert test_disk.stat().st_size == 2 * 1024**3
    subprocess_copy(test_disk, pristine)
    print("PASS fresh signed installer, native init, dynamic app and disk fixture", flush=True)


def subprocess_copy(src, dst):
    import subprocess
    subprocess.run(["cp", "--reflink=auto", "--sparse=always", src, dst], check=True)


with TLSRepo(a.repo, a.profile / "server.pem", a.profile / "server.key", handler=Handler) as server:
    server.mode = "normal"
    server.expired = manifest(a.profile, image, a.release, int(time.time()) - 60)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    if a.cap_check_only:
        before = snapshot()
        assert before[0][1:3] == (0, STABLE) and before[1] == a.release
        with guest(server, "unauthorized-launch") as g:
            ready(g, a.a)
            command(g, b"ln -s /os-update.elf /update-copy.elf", b"ln: '/update-copy.elf' -> '/os-update.elf'")
            command(g, b"readlink /update-copy.elf", b"/os-update.elf")
            command(g, b"run /update-copy.elf " + pin,
                    b"slot staging refused (status=-1)", 180)
            assert snapshot() == before
            g.send(b"rm /update-copy.elf\r")
            prompt(g)
            power(g)
        print("PASS the same verifier through an alternate path received no staging capability", flush=True)
        raise SystemExit(0)
    if not a.resume:
        assert not test_disk.exists() and not pristine.exists()
        install(server)
    initial = snapshot()
    assert initial[0][1:3] == (0, STABLE) and initial[1] == 0
    if not a.smoke_only and not a.after_rejections:
        with guest(server, "rejections") as g:
            ready(g, a.a)
            command(g, stage_cmd(b"0"*64), b"OS configuration missing or fingerprint mismatch")
            for case, msg in (
                ("bad-signature", b"OS manifest signature rejected"),
                ("expired", b"OS manifest format, sequence, expiry, or image size rejected"),
                ("tamper", b"image digest or format rejected"),
                ("truncate", b"HTTPS image chunk failed or was incomplete"),
            ):
                server.mode = case
                command(g, stage_cmd(), msg)
                print("PASS rejected", case, flush=True)
            check_files(g)
            power(g)
        assert snapshot() == initial
        with test_disk.open("rb", buffering=0) as f:
            assert raw_read(f, ESP_START + SLOT[1], len(image)) == bytes(len(image))
        print("PASS rejections left both the inactive payload and selector untouched", flush=True)
    if not a.smoke_only:
        server.mode = "normal"
        with guest(server, "cut-during-write") as g:
            ready(g, a.a)
            g.send(stage_cmd() + b"\r")
            expect(g, b"Writing inactive slot B")
            with test_disk.open("rb", buffering=0) as f:
                for _ in range(1000):
                    if raw_read(f, ESP_START + SLOT[1], 512) == image[:512]:
                        break
                    time.sleep(.001)
                else:
                    raise RuntimeError("inactive write never reached disk")
            g.stop_guest(signal.SIGSTOP)
            with test_disk.open("rb", buffering=0) as f:
                mid = (len(image) // 1024) * 512
                assert raw_read(f, ESP_START + SLOT[1] + mid//512, 512) == bytes(512)
            assert snapshot() == initial
            g.stop_guest(signal.SIGKILL)
            expect(g, pexpect.EOF, 20)
        with guest(server, "after-cut") as g:
            ready(g, a.a)
            check_files(g)
            power(g)
        print("PASS real power cut after first durable write but before full payload; previous slot and files survived", flush=True)

    server.mode = "normal"
    with guest(server, "valid-install") as g:
        ready(g, a.a)
        command(g, stage_cmd(), stage_ok, 180)
        check_files(g)
        assert snapshot()[0][1:3] == (0, ARMED)
        assert snapshot()[1] == a.release
        power(g, reboot=True)
    with guest(server, "promote") as g:
        ready(g, a.b, trial=True)
        check_files(g)
        power(g)
    with guest(server, "cold") as g:
        ready(g, a.b)
        check_files(g)
        command(g, stage_cmd(), b"slot staging refused (status=-22)")
        # The old installer still has the stale client on disk. The same
        # file fetched through an alternate name never receives staging
        # authority: only the current boot-slot client does.
        before = snapshot()
        command(g, b"ln -s /os-update.elf /stale-update.elf", b"ln: '/stale-update.elf' -> '/os-update.elf'")
        command(g, b"readlink /stale-update.elf", b"/os-update.elf")
        command(g, b"run /stale-update.elf " + pin, b"slot staging refused (status=-1)")
        assert snapshot() == before
        print("PASS mutable old verifier executed but received no staging authority", flush=True)
        check_files(g)
        power(g)
    assert b"[UPDATE] Using updater from the signed boot slot" in (a.work / "cold.log").read_bytes()
    assert snapshot()[0][1:3] == (1, STABLE) and snapshot()[1] == a.release
    print("PASS HTTPS update promoted on guest reboot, survived cold boot, preserved app and data, refused replay", flush=True)

    if not a.smoke_only:
        test_disk.unlink()
        subprocess_copy(pristine, test_disk)
        with guest(server, "arm-for-rollback") as g:
            ready(g, a.a)
            command(g, stage_cmd(), stage_ok, 180)
            power(g, reboot=True)
        with guest(server, "unconfirmed-trial") as g:
            expect(g, b"[BOOT] Source revision: " + a.b.encode())
            g.stop_guest(signal.SIGKILL)
            expect(g, pexpect.EOF, 20)
        with guest(server, "rolled-back") as g:
            ready(g, a.a, flag=b"unconfirmed trial; booting previous slot")
            check_files(g)
            command(g, stage_cmd(), b"slot staging refused (status=-22)")
            power(g)
        assert snapshot()[0][1:3] == (0, STABLE) and snapshot()[1] == a.release
        print("PASS killed unconfirmed trial, recovered old slot and replay checkpoint without Fedora updater", flush=True)
