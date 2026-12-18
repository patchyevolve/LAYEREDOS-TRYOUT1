#!/usr/bin/env python3
"""QEMU-only acceptance test. Creates and writes only the kit-local VM disk."""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import time
import pexpect

parser = argparse.ArgumentParser()
parser.add_argument("--tools", type=Path, required=True)
parser.add_argument("--expected-a", required=True)
parser.add_argument("--expected-b", required=True)
parser.add_argument("--cpus", type=int, default=1)
parser.add_argument("--disk-mib", type=int, default=128)
parser.add_argument("--certificate", type=Path, required=True)
parser.add_argument("--resume-installed",action="store_true",help="resume after this gate already installed the disposable disk")
args = parser.parse_args()
sys.path.insert(0,str(args.tools.resolve()))
from os_update import (ESP_START, META, SLOT, STABLE, ARMED, ATTEMPTED, state, raw_write,
                       raw_read, encode, checked_image, durable)
disk = Path("secure-test-nvme.raw")
test_marker = b"UPDATE_PRESERVES_OPER_DATA"
firmware = b"native UEFI (Secure Boot enforced by loader)"

def room():
    for n in range(45):
        avail=int(re.search(r"^MemAvailable:\s+(\d+)",Path("/proc/meminfo").read_text(),re.M)[1])
        psi=float(Path("/proc/pressure/memory").read_text().split()[1].split("=")[1])
        if avail>=6291456 and psi<.2: return
        time.sleep(2)
    raise RuntimeError("host memory headroom unavailable")

def guest(mode, logfile):
    room()
    g=pexpect.spawn("/usr/bin/bash",["launch.sh",mode],echo=False,timeout=100,dimensions=(48,160))
    g.logfile_read=logfile
    return g

def wait(g,msg,timeout=110): g.expect_exact(msg,timeout=timeout)

def command(g,cmd,marker):
    for _ in range(4):
        g.send(cmd+b"\r")
        wait(g,b"OS> ")
        if marker in g.before: return
    raise AssertionError((cmd,marker,g.before[-2000:]))

def shutdown(g):
    g.send(b"poweroff\r")
    wait(g,b"System poweroff.",90)
    wait(g,pexpect.EOF,25)
    g.close()
    assert g.exitstatus==0,g.exitstatus

def stage(name, fails=False):
    cmd=["python3","-B",str(args.tools/"os_update.py"),
         "--certificate",str(args.certificate),"--signature",name+".sig",name+".efi"]
    p=subprocess.run(cmd,capture_output=True)
    if fails:
        assert p.returncode==1 and b"signature invalid" in p.stderr,(p.stdout,p.stderr)
    else:
        assert p.returncode==0,(p.stdout,p.stderr)
        print(p.stdout.decode().strip(),flush=True)

def stats():
    with disk.open("rb") as f:
        return state(f)[0]

def boot(label,rev,flag=None,initial=False):
    with open(label+".log","wb") as log, guest("boot",log) as g:
        if flag: wait(g,flag)
        wait(g,firmware)
        wait(g,b"[BOOT] Source revision: "+rev.encode())
        if args.cpus>1: wait(g,f"[SMP] {args.cpus-1}/{args.cpus-1} AP(s) online".encode())
        wait(g,b"Mounted on 'nvme0p2'")
        wait(g,b"Try version or help.")
        # Native init and the shell can interleave on the UART. Use a
        # shell round trip instead of depending on the first prompt.
        for _ in range(5):
            g.send(b"echo OS_UPDATE_SHELL_READY\r")
            try:
                g.expect(rb"\r+\nOS_UPDATE_SHELL_READY\r+\n",timeout=12)
                wait(g,b"OS> ",12)
                break
            except pexpect.TIMEOUT:
                pass
        else:
            raise RuntimeError("no interactive guest shell after startup")
        command(g,b"cat /proc/1/status",b"Threads:\t1")
        if initial:
            command(g,b"writefile /update-proof "+test_marker,b"writefile: ok")
        command(g,b"cat /update-proof",test_marker)
        command(g,b"run /hello-dyn.elf",b"hello-dyn ALL TESTS PASSED")
        shutdown(g)

if not args.resume_installed:
    assert not disk.exists()
    with open("install.log","wb") as log, guest("install",log) as g:
        wait(g,firmware,140)
        wait(g,b"Type exactly INSTALL UEFI nvme0")
        g.send(b"INSTALL UEFI nvme0\r")
        wait(g,b"Installation complete. Power off",540)
        g.send(b"\x01x")
        wait(g,pexpect.EOF,40)
assert disk.stat().st_size==args.disk_mib*1024**2
assert stats()[1:3]==(0,STABLE)
print("PASS clean update-capable Secure Boot installation",flush=True)
boot("baseline",args.expected_a,initial=True)
seq,active,phase,_=stats()
assert active==0 and phase==STABLE

# Bad detached signature: no disk publication or boot changes.
stage("bad",fails=True)
assert stats()[0]==seq
print("PASS corrupt update rejected before touching the disk",flush=True)

# Simulate a power cut in the inactive image and during selector publication.
with disk.open("r+b",buffering=0) as f:
    (seq,active,phase,sizes),prev=state(f)
    payload=checked_image(Path("candidate.efi"))
    raw_write(f,ESP_START+SLOT[1],payload[:4096])
    durable(f)
    sizes=(sizes[0],len(payload))
    new=encode(seq+1,0,ARMED,sizes)
    raw_write(f,ESP_START+META[1-prev],new[:24])
    durable(f)
boot("after-torn-stage",args.expected_a)
assert stats()[:3]==(seq,0,STABLE)
print("PASS partial slot and torn selector leave old signed build and data bootable",flush=True)

# An offline fault after staging bypasses host verification; UEFI must refuse it.
stage("candidate")
with disk.open("r+b",buffering=0) as f:
    payload=checked_image(Path("candidate.efi"))
    offset=payload.index(b"OPERtur/TRY1 OS v")
    off=ESP_START+SLOT[1]+offset//512
    first=bytearray(raw_read(f,off))
    first[offset%512]^=1
    raw_write(f,off,first)
    durable(f)
boot("auth-reject",args.expected_a,b"firmware rejected slot signature")
boot("rejected-cleanup",args.expected_a,b"unconfirmed trial; booting previous slot")
assert stats()[1:3]==(0,STABLE)
print("PASS UEFI refused damaged slot after staging and booted previous slot",flush=True)

stage("candidate")
with open("trial-crash.log","wb") as log, guest("boot",log) as g:
    wait(g,b"starting one-shot trial",150)
    wait(g,b"[BOOT] Source revision: " + args.expected_b.encode(),100)
    g.kill(9)
    wait(g,pexpect.EOF,40)
assert stats()[1:3]==(0,ATTEMPTED)
boot("after-boot-crash",args.expected_a,b"unconfirmed trial; booting previous slot")
assert stats()[1:3]==(0,STABLE)
print("PASS hard stop during one-shot boot automatically falls back on restart",flush=True)

stage("candidate")
boot("promoted",args.expected_b,b"starting one-shot trial")
assert stats()[1:3]==(1,STABLE)
boot("persisted",args.expected_b)
assert stats()[1:3]==(1,STABLE)
print("PASS valid update becomes active only after PID 1, survives cold boot; data intact",flush=True)
