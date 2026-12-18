#!/usr/bin/env python3
"""Observe real QMP USB hotplug events on a disposable Secure Boot guest."""
import argparse
import json
import re
import shutil
import socket
import subprocess
from pathlib import Path

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from stage8_init_image import native_init_seed
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM, executable


def qmp_open(vm, address):
    if executable(vm.process.pid) != "qemu-system-x86_64":
        raise RuntimeError("not the disposable child")
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(10)
    try:
        sock.connect(str(address))
        return sock
    except BaseException:
        sock.close()
        raise


def qmp(requests, name, **args):
    requests.write(json.dumps({"execute": name, "arguments": args, "id": name}).encode() + b"\n")
    while True:
        reply = json.loads(requests.readline())
        if reply.get("id") == name:
            assert "return" in reply, reply
            return


def run(out, build):
    out.mkdir(mode=0o700)
    key, cert, seed, root, template, unsigned, signed = (out / suffix for suffix in
        ("key.pem", "cert.pem", "seed.json", "root.sfs", "template.raw", "unsigned.efi", "signed.efi"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "3", "-sha256", "-subj", "/CN=OPERtur disposable hotplug/",
                    "-keyout", str(key), "-out", str(cert)], check=True)
    try:
        store_with_test_certificate(OVMF/"vars.secboot.json", subprocess.check_output(
            ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)
        files = native_init_seed(build, recovery_only=True)
        files["init.activity"] = b"on\n"
        build_boot_sfs(build, root, files, total_blocks=8192)
        native_loader(build/"kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, template, None, signed_efi=signed)
    finally:
        key.unlink()

    order = [(b"detach", 4), (b"attach", 1), (b"attach", 2), (b"detach", 1), (b"attach", 1),
             (b"detach", 2), (b"detach", 1)]
    for cpus in (1, 16):
        disk, vars_, address, trace = (out / f"{cpus}.{s}" for s in ("raw", "json", "sock", "log"))
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, disk], check=True)
        shutil.copyfile(seed, vars_)
        with trace.open("xb") as log, VM(log, disk, vars_, cpus, usb_qmp=address) as vm:
            vm.wait_for(SECURE, 150)
            boot = vm.wait_for(b"INIT: activity feed ready", 160)
            assert b"[USB] Observing root-port presence on 1 controller(s)" in boot
            if cpus > 1:
                assert b"[SMP] 15/15 AP(s) online" in boot
            with qmp_open(vm, address) as sock, sock.makefile("rwb", buffering=0) as requests:
                assert "QMP" in json.loads(requests.readline())
                qmp(requests, "qmp_capabilities")
                for action, port in order:
                    device = f"fixture-{port}"
                    if action == b"attach":
                        qmp(requests, "device_add", driver="usb-tablet", bus="watcher.0",
                            port=str(port), id=device)
                    else:
                        qmp(requests, "device_del", id=device)
                    vm.wait_for(b"INIT: device " + action + b" type=1 bdf=", 12)
                    vm.wait_for(f" port={port} speed=".encode(), 5)
            vm.send(b"echo USB_GATE_ALIVE\r")
            vm.wait_for(b"\r\nUSB_GATE_ALIVE\r\n", 30)
            vm.wait_for(b"OS> ", 15)
            vm.send(b"poweroff\r")
            vm.wait_for(b"System poweroff.", 60)
            assert vm.process.wait(15) == 0
        raw = trace.read_bytes()
        records = re.findall(rb"INIT: device (attach|detach) type=1 bdf=([0-9a-fA-F]+) port=(\d+) speed=(\d+)", raw)
        assert len(records) == len(order), records
        assert [(action,int(port)) for action,_,port,_ in records] == order, records
        assert len({bdf for _,bdf,_,_ in records}) == 1, records
        assert all(int(speed) > 0 for action,_,_,speed in records if action == b"attach"), records
        assert b"KERNEL PANIC" not in raw
        print(f"PASS {cpus} vCPU: seven ordered USB attach/detach records, same controller, no duplicates", flush=True)


if __name__ == "__main__":
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("out", type=Path)
    spec = args.parse_args()
    run(spec.out.resolve(), Path("build").resolve())
