#!/usr/bin/env python3
"""Run native IPC regressions under the default shell in disposable Secure Boot VMs."""
import argparse
import re
from pathlib import Path
import shutil
import subprocess

from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
import mk_uefi_disk
from stage8_init_image import native_init_seed
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM

GATES = (
    ("eventfd-gate", b"EVENTFD-GATE PASS"),
    ("epoll-buffer", b"EPOLL BUFFER PASS"),
    ("socket-fd", b"SOCKET FD PASS"),
    ("poll-gate", b"POLL-GATE PASS"),
    ("cloexec-gate", b"CLOEXEC-GATE PASS"),
    ("pipe-lifetime", b"PIPE LIFETIME PASS"),
    ("timerfd-gate", b"TIMERFD-GATE PASS"),
    ("signalfd-gate", b"SIGNALFD-GATE PASS"),
    ("child-event", b"CHILD-EVENT PASS"),
    ("mqueue-gate", b"MQUEUE-GATE PASS"),
    ("mqueue-capacity", b"MQ CAPACITY PASS"),
    ("sysv-shm-gate", b"SYSV-SHM PASS"),
    ("shm-capacity", b"SHM CAPACITY PASS"),
    ("shm-controls", b"SHM CONTROL PASS"),
    ("shm-map-gate", b"SHM-MAP PASS"),
    ("shm-lifetime", b"SHM-LIFETIME PASS"),
    ("proc-view", b"PROC-VIEW PASS"),
    ("protection", b"PROTECTION PASS"),
)
TARGETS = ("rootfs", "build/kernel-uefi.elf", "build/init-c.elf", "build/serviced-c.elf",
           "build/session-console-c.elf", *(f"build/{name}-c.elf" for name, _ in GATES))


def test(build,out,cpus,fault_rounds,power_pressure=False,min_memory=0):
    out.mkdir()
    key, cert, seed, disk = (out/name for name in ("fixture.key", "fixture.pem",
                                                   "seed.json", "template.raw"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "3", "-sha256", "-subj", "/CN=OPERtur disposable IPC test/",
                    "-keyout", str(key), "-out", str(cert)], check=True)
    store_with_test_certificate(OVMF/"vars.secboot.json", subprocess.check_output(
        ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)
    payload = native_init_seed(build)
    for name, _ in GATES:
        payload[name + ".elf"] = (build/(name + "-c.elf")).read_bytes()
    sfs, unsigned, signed = (out/name for name in ("ipc.sfs", "unsigned.efi", "signed.efi"))
    build_boot_sfs(build, sfs, payload, total_blocks=8192)
    try:
        native_loader(build/"kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, sfs, disk, None, signed_efi=signed)
    finally:
        key.unlink()

    for cpu in cpus:
        work, vars_ = out/f"ipc-{cpu}.raw", out/f"ipc-{cpu}.json"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", disk, work], check=True)
        shutil.copyfile(seed, vars_)
        logfile = out/f"ipc-{cpu}.log"
        with logfile.open("xb") as log, VM(log, work, vars_, cpu) as vm:
            vm.wait_for(SECURE, 150)
            up = vm.wait_for(b"USER> ", 150)
            if cpu > 1:
                assert f"[SMP] {cpu-1}/{cpu-1} AP(s) online".encode() in up
            for filename, expected in GATES:
                vm.send(f"run /{filename}.elf\r".encode())
                got = vm.wait_for(b"USER> ", 55)
                assert expected in got, (filename, got[-1600:])
                print(f"PASS {cpu} vCPU: {expected.decode()}", flush=True)
            for _ in range(fault_rounds):
                vm.send(b"run /shm-map-gate.elf\r")
                got = vm.wait_for(b"USER> ", 55)
                assert b"SHM-MAP PASS" in got, got[-1600:]
            print(f"PASS {cpu} vCPU: {fault_rounds} extra fork/shared demand-fault rounds", flush=True)
            if power_pressure:
                assert b"INIT: monitoring kernel events and child exits" in up
                vm.send(b"recovery\r")
                vm.wait_for(b"OS> ",60)
                vm.send(b"fault pressure\r")
                # Integrated boot log is inspected below; tolerate harmless
                # record ordering between the worker and prompt.
                vm.wait_for(b"Pressure check: oversized allocation safely refused",60)
                vm.wait_for(b"OS> ",60)
                vm.send(b"version\r")
                vm.wait_for(b"OPERtur/TRY1 OS v",45)
                vm.wait_for(b"OS> ",45)
            vm.send(b"poweroff\r")
            vm.wait_for(b"[POWER] Block cache synced", 80)
            vm.wait_for(b"System poweroff.", 40)
            assert vm.process.wait(15) == 0
        data = logfile.read_bytes()
        assert b"KERNEL PANIC" not in data and b"PAGE FAULT" not in data
        if min_memory:
            detected=re.search(rb"\[BOOT\] Detected memory: (\d+) MB",data)
            assert detected and min_memory<=int(detected[1])<=1024,detected
            pages=re.search(rb"\[PMM\] Free: (\d+) pages",data)
            assert pages and int(pages[1])*4*10>=min_memory*1024*9,pages
            print(f"PASS {cpu} vCPU: EFI exposes {int(detected[1])} MiB and PMM admits {int(pages[1])} free pages",flush=True)
        if power_pressure:
            event=re.search(rb"INIT: allocation pressure pid=(\d+) pages=(\d+) free=(\d+)",data)
            assert event and int(event[2])>100000 and int(event[3])>50000, data[-4000:]
            assert data.count(b"INIT: power event mode=1 requester=")==1, data[-4000:]
            print(f"PASS {cpu} vCPU: actual allocation refusal and accepted power request reach PID 1",flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("out", type=Path)
    p.add_argument("--cpus", choices=("1", "16", "1,16"), default="1,16")
    p.add_argument("--fault-rounds", type=int, default=12)
    p.add_argument("--min-memory",type=int,default=0,help="required guest memory in MiB")
    p.add_argument("--power-pressure",action="store_true")
    p.add_argument("--build", action="store_true", help="build all fixture programs with make first")
    args = p.parse_args()
    if args.build:
        subprocess.run(["make", "-j2", *TARGETS], check=True)
    test(Path("build").resolve(), args.out.resolve(), [int(x) for x in args.cpus.split(",")],args.fault_rounds,args.power_pressure,args.min_memory)
