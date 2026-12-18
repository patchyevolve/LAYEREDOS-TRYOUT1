#!/usr/bin/env python3
"""Secure Boot acceptance and rejection checks; only temporary firmware stores."""
import argparse
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import uuid

from mk_secure_diag_iso import package, sign
from test_bios_iso import Guest, checksum

STORE = Path("/usr/share/edk2/ovmf")
ACCEPT = b"OPERtur: Secure Boot enforcement active; loading embedded diagnostics."
REJECT = b"Access Denied"


class VM(Guest):
    def __init__(self, qemu, firmware, log, iso, variables, usb, disk, enforce=True):
        args = [qemu, "-accel", "tcg", "-machine", "q35,smm=off", "-m", "512M",
                "-smp", "1", "-display", "none", "-monitor", "none", "-serial",
                "stdio", "-nic", "none", "-no-reboot", "-bios", str(firmware),
                "-device", f"uefi-vars-x64,jsonfile={variables},force-secure-boot={'on' if enforce else 'off'}"]
        if usb:
            args += ["-device", "qemu-xhci,id=xhci", "-drive",
                     f"file={iso},format=raw,if=none,id=bootusb,readonly=on",
                     "-device", "usb-storage,bus=xhci.0,drive=bootusb,bootindex=1"]
        else:
            args += ["-boot", "d", "-cdrom", str(iso)]
        if disk:
            args += ["-drive", f"file={disk},format=raw,if=ide"]
        self.log = log
        self.pending = b""
        self.process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, bufsize=0)


def store_with_test_certificate(template, certificate, out):
    values = json.loads(template.read_text())
    esl = (uuid.UUID("a5c059a1-94e4-4aa7-87b5-ab155c2bf072").bytes_le +
           struct.pack("<III", 28 + 16 + len(certificate), 0, 16 + len(certificate)) +
           uuid.uuid4().bytes_le + certificate)
    db = next(v for v in values["variables"] if v["name"] == "db")
    db["data"] += esl.hex()
    out.write_text(json.dumps(values))


def check(a, d, logs):
    template = a.template
    key, pem = d / "vm.key", d / "vm.pem"
    subprocess.run(["openssl", "req", "-new", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-sha256", "-days", "3", "-subj", "/CN=OPERtur disposable Secure Boot test/",
                    "-keyout", str(key), "-out", str(pem)], check=True, stderr=subprocess.DEVNULL)
    cert = subprocess.check_output(["openssl", "x509", "-in", str(pem), "-outform", "der"])
    trusted = d / "trusted.json"
    store_with_test_certificate(template, cert, trusted)
    signed, iso, broken = d / "signed.efi", d / "signed.iso", d / "tampered.iso"
    sign(a.efi, pem, key, signed)
    package(signed, iso)
    data = signed.read_bytes()
    payload = b"OPERtur live diagnostic shell"
    at = data.index(payload)
    mutated = d / "tampered.efi"
    mutated.write_bytes(data[:at] + b"X" + data[at + 1:])
    package(mutated, broken)
    disk = d / "untouched.raw"
    with disk.open("wb") as stream:
        stream.write(b"Diagnostics must not change this disk")
        stream.truncate(32 * 1024 * 1024)
    before = checksum(disk)

    def vm(log, name, image, seed, **kw):
        vars_path = d / f"{name}-vars.json"
        shutil.copyfile(seed, vars_path)
        return VM(a.qemu, a.firmware, log, image, vars_path, disk=disk, **kw)

    def accepts(name, usb):
        with (logs / f"{name}.log").open("wb") as log, vm(
                log, name, iso, trusted, usb=usb) as g:
            g.wait_for(ACCEPT, 60)
            g.wait_for(b"[BOOT] Loader: native UEFI (Secure Boot enforced by loader)")
            g.wait_for(b"[FB] UEFI framebuffer active")
            g.wait_for(b"[DIAG] Live only: physical storage drivers disabled.")
            g.wait_for(b"OS> ", 40)
            g.shell("version", b"Layered x86-64 Kernel")

    def rejects(name, image, seed):
        logpath = logs / f"{name}.log"
        with logpath.open("wb") as log, vm(log, name, image, seed, usb=False) as g:
            g.wait_for(REJECT, 60)
        if ACCEPT in logpath.read_bytes():
            raise RuntimeError(f"{name}: EFI application ran despite firmware rejection")

    accepts("trusted-cd", False)
    accepts("trusted-usb", True)
    rejects("untrusted", iso, template)
    rejects("tampered", broken, trusted)
    if checksum(disk) != before:
        raise RuntimeError("live diagnostics modified the attached disk")
    print("PASS: Secure Boot on, signed CD and USB boot; stock trust and tampered kernel rejected",
          flush=True)


def main():
    root = Path(__file__).resolve().parent.parent
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--efi", type=Path, default=root/"build/opertur-diag-unsigned.efi")
    p.add_argument("--firmware", type=Path, default=STORE/"OVMF.qemuvars.fd")
    p.add_argument("--template", type=Path, default=STORE/"vars.secboot.json")
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--logs", type=Path)
    args = p.parse_args()
    logs = args.logs or Path(tempfile.mkdtemp(prefix="opertur-sb-logs-"))
    logs.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix="opertur-sb-test-") as d:
            check(args, Path(d), logs)
    except (OSError, RuntimeError, subprocess.CalledProcessError, ValueError) as exc:
        p.exit(1, f"FAIL: {exc}; logs: {logs}\n")


if __name__ == "__main__":
    main()
