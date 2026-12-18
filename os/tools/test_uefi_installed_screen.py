#!/usr/bin/env python3
"""Check the UEFI installer and installed shell on the emulated screen."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

from test_bios_iso import Guest, checksum
from test_uefi_diag import QMP, expect, screen_rows


def check(a, logs, d):
    font_file = Path(__file__).resolve().parent.parent / "src/kernel/diagnostic_font.inc"
    font = {tuple(int(x, 16) for x in mask.split(", ")): chr(int(c))
            for mask, c in re.findall(r"\{ ([^{}]+) \}, /\* (\d+) \*/", font_file.read_text())}

    def launch(log, disk, tag, install):
        sock = d / f"{tag}.sock"
        var = d / f"{tag}.fd"
        shutil.copyfile(a.ovmf_vars, var)
        return Guest(log, a.qemu, disk, a.iso if install else None,
                     nvme=install, nvme_serial="opertur-install",
                     machine="q35" if install else "pc",
                     firmware=(a.ovmf_code, var), qmp=sock), sock

    def keys(q, *values):
        for key in values:
            q.execute("human-monitor-command", **{"command-line": f"sendkey {key} 35"})
            time.sleep(.10)

    def screen(q, name, *strings):
        shot = logs / f"{name}.ppm"
        time.sleep(.25)
        q.execute("screendump", filename=str(shot.resolve()))
        lines = screen_rows(shot, font)
        for s in strings:
            expect(lines, s)

    blank = d / "blank.raw"
    with blank.open("wb") as stream:
        stream.truncate(64 * 1024 * 1024)
    initial = checksum(blank)
    with (logs / "installer.log").open("wb") as log:
        g, sock = launch(log, blank, "installer", True)
        with g:
            g.wait_for(b"The highlighted entry", 60)
            with QMP(sock) as q:
                keys(q, "n")
                g.wait_for(b"Type exactly INSTALL UEFI nvme0 and press Enter:", 65)
                screen(q, "installer", "UEFI INSTALLER", "INSTALL UEFI nvme0")
                keys(q, "esc")
                g.wait_for(b"Cancelled. Nothing written.")
    if initial != checksum(blank):
        raise RuntimeError("the cancelled installer changed its virtual target")
    print("PASS: installer prompt on screen, keyboard Escape, no disk writes", flush=True)

    raw = d / "installed.raw"
    subprocess.run(["xorriso", "-osirrox", "on", "-indev", str(a.iso),
                    "-extract", "/boot/install-uefi.img", str(raw)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    raw.chmod(0o600)
    with (logs / "installed.log").open("wb") as log:
        g, sock = launch(log, raw, "installed", False)
        with g:
            g.wait_for(b"OPERtur installed GRUB platform: efi", 65)
            g.wait_for(b"[FB] UEFI framebuffer active", 50)
            g.wait_for(b"[SFS] Mounted on 'ata0p2'")
            g.wait_for(b"OS> ")
            with QMP(sock) as q:
                keys(q, *"version", "ret")
                g.wait_for(b"Layered x86-64 Kernel", 20)
                g.wait_for(b"OS> ")
                screen(q, "installed", "UEFI INSTALLED SYSTEM", "OS> version",
                       "Layered x86-64 Kernel")
            g.shell("echo FRAMEBUFFER_INSTALL_OK > /screen-check", b"screen-check")
    with (logs / "reboot.log").open("wb") as log:
        g, _ = launch(log, raw, "reboot", False)
        with g:
            g.wait_for(b"[BOOT] Firmware: UEFI (serial disk mode)", 70)
            g.wait_for(b"OS> ")
            g.shell("cat /screen-check", b"FRAMEBUFFER_INSTALL_OK")
    print("PASS: disk-only UEFI graphical shell, virtual keyboard, serial and persistent file", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    root = Path(__file__).resolve().parent.parent
    fw = Path("/usr/share/edk2/ovmf")
    p.add_argument("--iso", type=Path, default=root / "opertur.iso")
    p.add_argument("--ovmf-code", type=Path, default=fw / "OVMF_CODE.fd")
    p.add_argument("--ovmf-vars", type=Path, default=fw / "OVMF_VARS.fd")
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--logs", type=Path)
    a = p.parse_args()
    logs = a.logs or Path(tempfile.mkdtemp(prefix="opertur-installed-screen-logs-"))
    logs.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix="opertur-installed-screen-") as d:
            check(a, logs, Path(d))
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"FAIL: {exc}; logs and screenshots: {logs}\n")


if __name__ == "__main__":
    main()
