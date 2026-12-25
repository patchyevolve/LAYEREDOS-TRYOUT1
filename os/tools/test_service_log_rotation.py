#!/usr/bin/env python3
"""Installed Secure Boot gate: bounded service log, exact retention and reboot."""
import argparse
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess

from mk_secure_diag_iso import sign
from mk_secure_install_iso import build as build_iso, native_loader
import mk_uefi_disk
from mksfs import build_boot_sfs
from test_bios_iso import Guest
from test_secure_diag import store_with_test_certificate

OVMF = Path("/usr/share/edk2/ovmf")
SECURE = b"[BOOT] Loader: native UEFI (Secure Boot enforced by loader)"
DONE = b"LOG FIXTURE PASS: two rotations, bounded files and exact bytes"


def executable(pid):
    try:
        return Path(os.readlink(f"/proc/{pid}/exe")).name
    except OSError:
        return ""


class VM(Guest):
    def __init__(self, log, disk, variables, cpus, media=None, *, ethernet=False, usb_qmp=None, repository_port=None, udp_echo_port=None, capture=None, dns_port=None, keyboard_qmp=None, public_ipv4=False, two_node=False, accel="tcg"):
        if any(executable(p.name) == "qemu-system-x86_64"
               for p in Path("/proc").iterdir() if p.name.isdigit()):
            raise RuntimeError("another QEMU is running; refusing to start a guest")
        if int(re.search(r"MemAvailable:\s+(\d+)", Path("/proc/meminfo").read_text())[1]) < 6291456:
            raise RuntimeError("below 6 GiB available on the host")
        if accel not in ("tcg", "kvm") or (media is not None and accel != "tcg"):
            raise ValueError("install uses TCG; installed guests may use KVM")
        args = [
            "qemu-system-x86_64", "-accel", "kvm" if accel == "kvm" else "tcg,thread=multi",
            "-machine", "q35,smm=off", "-smp", str(cpus), "-m", "1024",
            "-cpu", "host" if accel == "kvm" else "qemu64,+rdrand", "-display", "none", "-monitor", "none",
            "-no-reboot", "-chardev", "stdio,id=serial,signal=off",
            "-serial", "chardev:serial",
            "-bios", str(OVMF/"OVMF.qemuvars.fd"),
            "-device", f"uefi-vars-x64,jsonfile={variables},force-secure-boot=on",
            "-drive", f"file={disk},format=raw,cache=directsync,if=none,id=testdisk",
            "-device", "nvme,serial=opertur-install,mqes=7,drive=testdisk",
        ]
        if two_node:
            if cpus != 4:
                raise ValueError("two-node profile requires four vCPUs")
            args[args.index("-smp") + 1] = "4,sockets=2,cores=2,threads=1"
            args += [
                "-object", "memory-backend-ram,id=ram0,size=512M",
                "-object", "memory-backend-ram,id=ram1,size=512M",
                "-numa", "node,nodeid=0,cpus=0-1,memdev=ram0",
                "-numa", "node,nodeid=1,cpus=2-3,memdev=ram1",
                "-numa", "dist,src=0,dst=1,val=24",
            ]
        if keyboard_qmp is not None:
            if usb_qmp is not None:
                raise ValueError("only one fixture QMP socket is supported")
            args += ["-qmp", f"unix:{keyboard_qmp},server=on,wait=off"]
        if usb_qmp is not None:
            args += ["-device", "qemu-xhci,id=watcher,p2=4,p3=0",
                     "-device", "usb-tablet,id=fixture-4,bus=watcher.0,port=4",
                     "-qmp", f"unix:{usb_qmp},server=on,wait=off"]
        if public_ipv4:
            if media is not None or ethernet or any(x is not None for x in
                    (repository_port, udp_echo_port, capture, dns_port)):
                raise ValueError("public IPv4 must be an installed boot without fixture forwards")
            args += ["-netdev", "user,id=wan,ipv6=off,restrict=off",
                     "-device", "e1000,netdev=wan"]
        elif dns_port is not None:
            if (type(dns_port) is not int or not 1 <= dns_port <= 65535 or
                    ethernet or repository_port is not None or udp_echo_port is not None or
                    capture is not None):
                raise ValueError("invalid dedicated loopback DNS fixture configuration")
            args += ["-netdev", f"socket,id=dns,connect=127.0.0.1:{dns_port}",
                     "-device", "e1000,netdev=dns"]
        elif repository_port is not None:
            if type(repository_port) is not int or not 1 <= repository_port <= 65535:
                raise ValueError("invalid loopback fixture port")
            rule = ("user,id=repo,restrict=on,guestfwd=tcp:10.0.2.100:8443-"
                    f"cmd:nc 127.0.0.1 {repository_port}")
            args += ["-netdev", rule, "-device", "e1000,netdev=repo"]
        elif ethernet:
            net = "user,id=view,restrict=on"
            if udp_echo_port is not None:
                if type(udp_echo_port) is not int or not 1 <= udp_echo_port <= 65535:
                    raise ValueError("invalid loopback UDP fixture port")
                net += f",hostfwd=udp:127.0.0.1:{udp_echo_port}-:9999"
            args += ["-netdev", net,
                     "-device", "e1000,netdev=view,mac=52:54:00:12:34:56"]
        else:
            args += ["-nic", "none"]
        if capture is not None:
            if not ethernet or repository_port is not None or "," in str(capture):
                raise ValueError("capture requires the dedicated fixture NIC and a simple path")
            args += ["-object", f"filter-dump,id=viewcap,netdev=view,file={capture}"]
        args += ["-boot", "d", "-cdrom", str(media)] if media else ["-boot", "c"]
        self.disk_argument=f"file={disk},format=raw,cache=directsync,if=none,id=testdisk".encode()
        self.log, self.pending = log, b""
        self.process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, bufsize=0)

    def check_guest(self):
        pid=self.process.pid
        proc=Path("/proc")/str(pid)
        if executable(pid)!="qemu-system-x86_64" or self.disk_argument not in (proc/"cmdline").read_bytes().split(b"\0"):
            raise RuntimeError("refusing to control any process other than this disposable child QEMU")

    def send(self,data):
        self.check_guest()
        super().send(data)

    def cut(self):
        fd=os.pidfd_open(self.process.pid)
        try:
            self.check_guest()
            signal.pidfd_send_signal(fd,signal.SIGKILL)
        finally:
            os.close(fd)


def test(out, build, profiles, prebuilt):
    out.mkdir()
    seed = out/"trusted-vars.json"
    key, cert = out/"fixture.key", out/"fixture.pem"
    subprocess.run(["openssl", "req", "-new", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-sha256", "-days", "3", "-subj", "/CN=OPERtur disposable log gate/",
                    "-keyout", str(key), "-out", str(cert)], check=True)
    der = subprocess.check_output(["openssl", "x509", "-in", str(cert), "-outform", "der"])
    store_with_test_certificate(OVMF/"vars.secboot.json", der, seed)
    version = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
    extra = {
        "init.autostart": b"enabled\n",
        "init.default": b"flood /log-fixture.elf - 0 background env:WRITE_LOG=1\n",
        "serviced.elf": (build/"serviced-c.elf").read_bytes(),
        "init.elf": (build/"init-c.elf").read_bytes(),
        "log-fixture.elf": (build/"service-log-fixture-c.elf").read_bytes(),
    }
    root = out/"fixture.sfs"
    build_boot_sfs(build, root, extra, total_blocks=8192)
    iso = out/"fixture.iso"
    template = out/"blank.raw"
    try:
        if prebuilt:
            unsigned = out/"fixture-unsigned.efi"
            signed = out/"fixture-signed.efi"
            native_loader(build/"kernel-uefi.elf", unsigned, "DISK")
            sign(unsigned, cert, key, signed)
            mk_uefi_disk.DISK_BYTES = 2 * 1024**3
            mk_uefi_disk.build_uefi_disk(None, root, template, None, signed_efi=signed)
        else:
            build_iso(build/"kernel-uefi.elf", root, iso, cert, key)
            with template.open("xb") as stream:
                stream.truncate(2 * 1024**3)
    finally:
        key.unlink()

    def guest(name, disk, cpus, media=None):
        variables = out/f"{name}.json"
        shutil.copyfile(seed, variables)
        return VM((out/f"{name}.log").open("xb"), disk, variables, cpus, media)

    # The installer writes only the disposable template. Userspace services
    # start on the first disk boot, not while the installer is running.
    if not prebuilt:
        with guest("install", template, profiles[0], iso) as g, g.log:
            g.wait_for(SECURE, 130)
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 480)

    for cpu in profiles:
        disk = out/f"run-{cpu}.raw"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, disk], check=True)
        for n in (1, 2):
            with guest(f"run-{cpu}-{n}", disk, cpu) as g, g.log:
                data = g.wait_for(SECURE, 130)
                data += g.wait_for(b"SERVICED: finished successfully", 300)
                online = (f"[SMP] {cpu-1}/{cpu-1} AP(s) online".encode()
                          if cpu > 1 else b"[SMP] Single CPU, skipping AP bring-up")
                assert online in data, data[-2000:]
                assert b"log storage unavailable" not in data, data[-2000:]
                g.send(b"echo LOG_GATE_PROMPT\r")
                g.wait_for(b"\r\nLOG_GATE_PROMPT\r\n")
                g.wait_for(b"OS> ")
                g.send(b"version\r")
                g.wait_for(f"Source revision: {version}\r\n".encode())
                g.wait_for(b"OS> ")
                if not prebuilt:
                    g.send(b"df\r")
                    df=g.wait_for(b"OS> ",60)
                    capacity=re.search(rb"^nvme0p2[ \t]+([0-9]+)[ \t]+[0-9]+[ \t]+[0-9]+[^\r\n]* /[ \t]*\r?$",df,re.M)
                    assert capacity and int(capacity[1])>1900000,df[-1600:]
                g.send(b"run /hello-dyn.elf\r")
                g.wait_for(b"hello-dyn ALL TESTS PASSED",60)
                g.wait_for(b"OS> ")
                g.send(b"run /log-fixture.elf\r")
                g.wait_for(DONE)
                g.wait_for(b"OS> ")
                g.send(b"poweroff\r")
                g.wait_for(b"[POWER] Block cache synced", 80)
                g.wait_for(b"System poweroff.", 60)
                assert g.process.wait(15) == 0
        print(f"PASS {cpu} vCPU: Secure Boot, release identity, dynamic app, exact log rotation and cold persistence", flush=True)


def check_archive_error(out, clean_disk, seed):
    # Use a copy of the already verified disposable disk. Make the archive
    # destination unusable, then prove that the writer still drains and exits.
    out.mkdir()
    disk = out/"error.raw"
    subprocess.run(["cp", "--reflink=auto", "--sparse=always", clean_disk, disk], check=True)
    variables = out/"vars.json"
    shutil.copyfile(seed, variables)
    with (out/"console.log").open("xb") as log, VM(log, disk, variables, 1) as g:
        g.wait_for(SECURE, 130)
        g.wait_for(b"SERVICED: finished successfully", 110)

        def checkpoint(label):
            g.send(b"echo " + label + b"\r")
            g.wait_for(b"\r\n" + label + b"\r\n")
            g.wait_for(b"OS> ")

        def shell(command):
            g.send(command + b"\r")
            return g.wait_for(b"OS> ", 60)

        checkpoint(b"LOG_ERROR_READY")
        shell(b"mv /services.log.1 /archive-original")
        shell(b"mkdir /services.log.1")
        assert b"Type : directory" in shell(b"stat /services.log.1")
        shell(b"rm /log-fixture-done")
        assert b"writefile: ok" in shell(
            b"writefile /services.conf flood /log-fixture.elf - 0 background env:WRITE_LOG=1")
        g.send(b"run /serviced.elf\r")
        g.wait_for(b"SERVICED: log storage unavailable; discarding service output", 140)
        g.wait_for(b"SERVICED: finished successfully", 160)
        checkpoint(b"LOG_ERROR_WRITER_FINISHED")
        assert b"Size : 262144 bytes" in shell(b"stat /services.log")
        assert b"Type : directory" in shell(b"stat /services.log.1")
        assert b"Size : 0 bytes" in shell(b"stat /log-fixture-done")
        g.send(b"poweroff\r")
        g.wait_for(b"System poweroff.", 65)
        assert g.process.wait(15) == 0
    print("PASS archive error: active log bounded, writer completed, console responsive", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--build", type=Path, default=Path("build"))
    parser.add_argument("--archive-error", action="store_true", help="also reject an unusable archive destination")
    parser.add_argument("--prebuilt", action="store_true", help="boot prebuilt scratch disk; skips installer qualification")
    parser.add_argument("--cpus", choices=("16", "1", "16,1"), default="16,1")
    a = parser.parse_args()
    out = a.out.resolve()
    profiles = list(map(int, a.cpus.split(",")))
    test(out, a.build.resolve(), profiles, a.prebuilt)
    if a.archive_error:
        check_archive_error(out/"archive-error", out/f"run-{profiles[0]}.raw", out/"trusted-vars.json")
