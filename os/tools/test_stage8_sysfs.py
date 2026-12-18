#!/usr/bin/env python3
"""Check read-only system device views with and without a real virtual NIC."""
import argparse
import re
from pathlib import Path
import shutil
import socket
import subprocess
import struct
import time

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from stage8_init_image import native_init_seed
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM

TARGETS = ("rootfs", "build/kernel-uefi.elf", "build/init-c.elf",
           "build/serviced-c.elf", "build/session-console-c.elf", "build/system-view-c.elf", "build/cpu-view-c.elf", "build/loopback-c.elf")


def ethernet_frames(capture):
    raw = capture.read_bytes()
    if len(raw) < 24:
        return
    endian = {b"\xd4\xc3\xb2\xa1":"<", b"\xa1\xb2\xc3\xd4":">",
              b"\x4d\x3c\xb2\xa1":"<", b"\xa1\xb2\x3c\x4d":">"}[raw[:4]]
    assert struct.unpack_from(endian+"I",raw,20)[0]==1
    pos=24
    while pos+16<=len(raw):
        n=struct.unpack_from(endian+"I",raw,pos+8)[0]
        pos+=16
        frame=raw[pos:pos+n]
        pos+=n
        yield frame


def wire_payloads(capture):
    """Check the dedicated fixture's Ethernet capture independently."""
    seen=set()
    for frame in ethernet_frames(capture):
        if len(frame)<42 or frame[12:14]!=b"\x08\x00" or frame[23]!=17:
            continue
        ip=frame[14:]
        start=(ip[0]&15)*4
        if start<20 or start+8>len(ip): continue
        sport, _, udp_len, checksum=struct.unpack_from(">HHHH",ip,start)
        if sport!=9999 or not checksum or udp_len<8 or start+udp_len>len(ip):
            continue
        udp=ip[start:start+udp_len]
        pseudo=ip[12:20]+b"\x00\x11"+struct.pack(">H",udp_len)+udp
        if len(pseudo)&1: pseudo+=b"\x00"
        total=sum(struct.unpack(">"+"H"*(len(pseudo)//2),pseudo))
        while total>>16: total=(total&65535)+(total>>16)
        if total==65535:
            seen.add(udp[8:])
    return seen


def assert_loopback_private(capture):
    loop6=b"\0"*15+b"\1"
    for frame in ethernet_frames(capture):
        if len(frame)>=34 and frame[12:14]==b"\x08\0":
            assert frame[26]!=127 and frame[30]!=127, "IPv4 loopback escaped Ethernet"
        if len(frame)>=54 and frame[12:14]==b"\x86\xdd":
            assert frame[22:38]!=loop6 and frame[38:54]!=loop6, "IPv6 loopback escaped Ethernet"


def test(build, out, only=None, probe_udp=False):
    out.mkdir()
    key, cert, seed, disk = (out/name for name in ("fixture.key", "fixture.pem",
                                                   "seed.json", "template.raw"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "3", "-sha256", "-subj", "/CN=OPERtur disposable device views/",
                    "-keyout", str(key), "-out", str(cert)], check=True)
    store_with_test_certificate(OVMF/"vars.secboot.json", subprocess.check_output(
        ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)
    files = native_init_seed(build)
    files["system-view.elf"] = (build/"system-view-c.elf").read_bytes()
    files["cpu-view.elf"] = (build/"cpu-view-c.elf").read_bytes()
    files["loopback.elf"]=(build/"loopback-c.elf").read_bytes()
    root, unsigned, signed = (out/name for name in ("views.sfs", "unsigned.efi", "signed.efi"))
    build_boot_sfs(build, root, files, total_blocks=8192)
    try:
        native_loader(build/"kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, disk, None, signed_efi=signed)
    finally:
        key.unlink()
    for cpus, ethernet in ((1, False), (16, False), (1, True), (16, True)):
        if only is not None and cpus != only:
            continue
        profile = f"{cpus}-{'nic' if ethernet else 'no-nic'}"
        work, vars_ = out/f"{profile}.raw", out/f"{profile}.json"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", disk, work], check=True)
        shutil.copyfile(seed, vars_)
        udp_port = None
        if ethernet and probe_udp:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as bind:
                bind.bind(("127.0.0.1", 0))
                udp_port = bind.getsockname()[1]
        with (out/f"{profile}.log").open("xb") as log, VM(log, work, vars_, cpus,
                ethernet=ethernet, udp_echo_port=udp_port,
                capture=out/f"{profile}.pcap" if udp_port else None) as vm:
            vm.wait_for(SECURE, 150)
            boot = vm.wait_for(b"USER> ", 180)
            if cpus > 1:
                assert f"[SMP] {cpus-1}/{cpus-1} AP(s) online".encode() in boot
            assert b"User process spawned" not in boot
            vm.send(b"run /hello.elf\r")
            demo = vm.wait_for(b"USER> ", 45)
            assert b"Hello from OPERtur user mode!" in demo, demo[-1600:]
            vm.send(b"run /system-view.elf " + (b"nic" if ethernet else b"no-nic") + b"\r")
            got = vm.wait_for(b"USER> ", 60)
            assert b"SYSTEM-VIEW PASS" in got, got[-1800:]
            for _ in range(2):
                vm.send(f"run /cpu-view.elf {cpus}\r".encode())
                data = vm.wait_for(b"USER> ", 60)
                assert b"CPU VIEW PASS" in data, data[-1800:]
            for port in (18101,18103,18105):
                vm.send(f"run /loopback.elf {port}\r".encode())
                result=vm.wait_for(b"USER> ",90)
                assert b"LOOPBACK PASS" in result,result[-2500:]
                if port==18101:
                    deadline=re.search(rb"TCP CONNECT DEADLINE PASS (\d+) ms; nonblocking (\d+) ms",result)
                    assert deadline and 640<=int(deadline[1])<=2500 and int(deadline[2])<300,result[-2500:]
            if udp_port:
                capture=out/f"{profile}.pcap"
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
                    udp.connect(("127.0.0.1", udp_port))
                    expected={f"OPERtur {cpus} {nonce}".encode()
                              for nonce in ("first-packet","next-packet!")}
                    for payload in expected: udp.send(payload)
                    stop=time.monotonic()+10
                    while time.monotonic()<stop:
                        if expected.issubset(wire_payloads(capture)): break
                        time.sleep(0.05)
                    else: raise AssertionError(("guest UDP wire echo missing",wire_payloads(capture)))
                print(f"PASS {profile}: both guest UDP wire echoes match payload and checksum", flush=True)
            vm.send(b"poweroff\r")
            vm.wait_for(b"System poweroff.", 60)
            assert vm.process.wait(15) == 0
        if udp_port:
            assert_loopback_private(out/f"{profile}.pcap")
        print(f"PASS {profile}: PCI, block, serial, memory, CPU, NIC, and three IPv4/IPv6 loopback rounds", flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("out", type=Path)
    p.add_argument("--build", action="store_true")
    p.add_argument("--cpu",choices=(1,16),type=int)
    p.add_argument("--udp-echo",action="store_true")
    args = p.parse_args()
    if args.build:
        subprocess.run(["make", "-j2", *TARGETS], check=True)
    test(Path("build").resolve(), args.out.resolve(), args.cpu, args.udp_echo)
