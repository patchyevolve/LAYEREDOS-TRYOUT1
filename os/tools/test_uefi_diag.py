#!/usr/bin/env python3
"""Verify diagnostic console pixels, PS/2 keyboard and panic hold in OVMF."""

import argparse
import json
from pathlib import Path
import re
import shutil
import socket
import subprocess
import tempfile
import time

from test_bios_iso import Guest, checksum


class QMP:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(10)
        self.sock.connect(str(path))
        self.stream = self.sock.makefile("rwb")
        json.loads(self.stream.readline())
        self.execute("qmp_capabilities")

    def execute(self, command, **args):
        self.stream.write(json.dumps({"execute": command, "arguments": args}).encode() + b"\n")
        self.stream.flush()
        for line in self.stream:
            reply = json.loads(line)
            if "error" in reply:
                raise RuntimeError(str(reply["error"]))
            if "return" in reply:
                return reply["return"]
        raise RuntimeError("QEMU monitor closed unexpectedly")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.stream.close()
        self.sock.close()


def screen_rows(path, font):
    raw = path.read_bytes()
    parts = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\n", raw)
    if not parts:
        raise RuntimeError("unexpected QEMU screenshot format")
    width, height = map(int, parts.groups())
    data = memoryview(raw)[parts.end():]
    scale = 2 if width >= 1000 else 1
    result = []
    for row in range(min(height // (16 * scale), 75)):
        cells = []
        for col in range(min(width // (8 * scale), 160)):
            glyph = []
            for y in range(16):
                i = ((row * 16 + y) * scale * width + col * 8 * scale) * 3
                glyph.append(sum((0x80 >> x) for x in range(8) if data[i + x * scale * 3] > 180))
            cells.append(font.get(tuple(glyph), '?'))
        result.append("".join(cells).rstrip())
    return result


def expect(lines, needle):
    if not any(needle in row for row in lines):
        raise RuntimeError(f"screen missing {needle!r}:\n" + "\n".join(lines))


def check(args, scratch, logs):
    listing = subprocess.run(
        ["xorriso", "-indev", str(args.iso), "-find", "/boot", "-type", "f", "-exec", "echo", "--"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True, text=True).stdout
    if "install.img" in listing or "install-uefi.img" in listing or "/boot/kernel.elf" not in listing:
        raise RuntimeError("ISO is missing the diagnostic kernel or contains an installation payload")

    include = (Path(__file__).resolve().parent.parent / "src/kernel/diagnostic_font.inc").read_text()
    font = {}
    for mask, char in re.findall(r"\{ ([^{}]+) \}, /\* (\d+) \*/", include):
        font[tuple(int(v, 16) for v in mask.split(", "))] = chr(int(char))
    if len(font) < 85:
        raise RuntimeError("failed to load diagnostic font")

    disk = scratch / "untouched.raw"
    with disk.open("wb") as f:
        f.write(b"DIAGNOSTICS MUST NOT OVERWRITE")
        f.truncate(64 * 1024 * 1024)
    before = checksum(disk)
    variables = scratch / "vars.fd"

    def launch(log, sock):
        shutil.copyfile(args.ovmf_vars, variables)
        return Guest(log, args.qemu, disk, args.iso, qmp=sock,
                     firmware=(args.ovmf_code, variables))

    live_sock = scratch / "live.sock"
    with (logs / "diag-live.log").open("wb") as log, launch(log, live_sock) as g:
        menu = g.wait_for(b"The highlighted entry", 65)
        if b"Live Diagnostics" not in menu or b"Install OPERtur" in menu:
            raise RuntimeError("expected a diagnostics-only GRUB menu")
        g.send(b"\r")
        g.wait_for(b"[FB] UEFI framebuffer active", 50)
        g.wait_for(b"OS> ", 50)
        with QMP(live_sock) as q:
            # Feed the real emulated keyboard path, not serial stdin.
            for key in [*"version", "ret"]:
                q.execute("human-monitor-command", **{"command-line": f"sendkey {key} 35"})
                time.sleep(0.10)
            g.wait_for(b"Layered x86-64 Kernel", 15)
            g.wait_for(b"OS> ", 15)
            shot = logs / "diag-live.ppm"
            q.execute("screendump", filename=str(shot.resolve()))
        lines = screen_rows(shot, font)
        expect(lines, "UEFI LIVE DIAGNOSTICS")
        expect(lines, "Shell ready")
        expect(lines, "OS> version")
        expect(lines, "Layered x86-64 Kernel")
        expect(lines, "OS>")

    panic_sock = scratch / "panic.sock"
    with (logs / "diag-panic.log").open("wb") as log, launch(log, panic_sock) as g:
        g.wait_for(b"The highlighted entry", 65)
        g.send(b"p")
        g.wait_for(b"Photograph the reason and checkpoint.\r\n", 60)
        # Serial is mirrored before the corresponding framebuffer character.
        time.sleep(0.25)
        with QMP(panic_sock) as q:
            shot = logs / "diag-panic.ppm"
            q.execute("screendump", filename=str(shot.resolve()))
            lines = screen_rows(shot, font)
            expect(lines, "KERNEL PANIC | HALTED")
            expect(lines, "Intentional page fault self-test")
            expect(lines, "Page fault (kernel mode)")
            expect(lines, "Vector 0Eh | RIP")
            expect(lines, "Fault address (CR2): 0000600000001000")
            time.sleep(6)
            held = logs / "diag-panic-held.ppm"
            q.execute("screendump", filename=str(held.resolve()))
            if shot.read_bytes() != held.read_bytes():
                raise RuntimeError("panic screen did not stay frozen")
    if checksum(disk) != before:
        raise RuntimeError("attached disk changed in live or panic mode")
    print("PASS: visible shell, PS/2 version command, pinned/frozen panic, disk unchanged", flush=True)


def main():
    root = Path(__file__).resolve().parent.parent
    ovmf = Path("/usr/share/edk2/ovmf")
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, default=root / "opertur-uefi-diag.iso")
    p.add_argument("--ovmf-code", type=Path, default=ovmf / "OVMF_CODE.fd")
    p.add_argument("--ovmf-vars", type=Path, default=ovmf / "OVMF_VARS.fd")
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--logs", type=Path)
    a = p.parse_args()
    logs = a.logs or Path(tempfile.mkdtemp(prefix="opertur-diag-logs-"))
    logs.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix="opertur-diag-test-") as tmp:
            check(a, Path(tmp), logs)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"FAIL: {exc}; logs and screenshots: {logs}\n")


if __name__ == "__main__":
    main()
