#!/usr/bin/env python3
"""Repeated native process launches from a fresh installed UEFI VM."""
from argparse import ArgumentParser
from pathlib import Path
import json
import shutil
import tempfile

from test_bios_iso import Guest

OVMF = Path("/usr/share/edk2/ovmf")



def run(iso, logs, pins):
    cases = (("demo.pkg", pins["demo.pkg"], b"PKG: verified demo 1.0 (14 bytes)"),
             ("demo.pkg", "0" * 64, b"PKG: digest mismatch"),
             ("extra.pkg", pins["extra.pkg"], b"PKG: unsupported or invalid archive"),
             ("order.pkg", pins["order.pkg"], b"PKG: unsupported or invalid archive"),
             ("short.pkg", pins["short.pkg"], b"PKG: unsupported or invalid archive"),
             ("large.pkg", pins["large.pkg"], b"PKG: unreadable or oversized archive"))
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opertur-process-vm-") as tmp:
        d = Path(tmp)
        disk, variables = d / "disk.raw", d / "vars.fd"
        with disk.open("wb") as f:
            f.truncate(48 * 1024 ** 2)

        def guest(log, media=None):
            shutil.copyfile(OVMF / "OVMF_VARS.fd", variables)
            return Guest(log, "qemu-system-x86_64", disk, media, nvme=True,
                         nvme_serial="opertur-install", memory=256,
                         firmware=(OVMF / "OVMF_CODE.fd", variables), stay_on_shutdown=False)

        with (logs / "install.log").open("wb") as log, guest(log, iso) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 300)

        count = 0
        for boot_no in (1, 2):
            with (logs / f"boot-{boot_no}.log").open("wb") as log, guest(log) as g:
                g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
                g.wait_for(b"OS> ", 60)
                for name, pin, expected in cases:
                    g.send(f"run /pkg.elf verify /{name} {pin}\r".encode())
                    out = g.wait_for(b"OS> ", 90)
                    if expected not in out or (b"verified" in out and b"verified" not in expected):
                        raise RuntimeError(out[-2000:])
                    count += 1
                print(f"PASS boot {boot_no}: trusted package accepted, invalid packages rejected", flush=True)
                def command(line, expected):
                    g.send(line.encode() + b"\r")
                    out = g.wait_for(b"OS> ", 90)
                    if expected not in out:
                        raise RuntimeError(out[-2000:])
                    return out

                if boot_no == 1:
                    command(f"run /pkg.elf install /demo.pkg {pins['demo.pkg']}",
                            b"requires a trusted /packages directory")
                    command("mkdir /packages", b"mkdir /packages")
                    command("writefile /packages/untracked independent", b"writefile: ok")
                    command("run /pkg.elf list", b"PKG: 0 verified package(s)")
                    command(f"run /pkg.elf install /demo.pkg {pins['demo.pkg']}",
                            b"PKG: installed demo 1.0")
                    command(f"run /pkg.elf install /second.pkg {pins['second.pkg']}",
                            b"PKG: not installed")
                    command("cat /packages/demo", b"hello package")
                    command("run /pkg.elf info demo", b"PKG: installed demo 1.0 (14 bytes)")
                    output = command("run /pkg.elf list", b"PKG: 1 verified package(s)")
                    assert b"PKG: installed demo 1.0 (14 bytes)" in output and b"untracked" not in output, output
                    # Make a verified staging snapshot with only the payload
                    # link visible, then cold boot before invoking recovery.
                    command("cp /recovery-data /packages/.recovery.stage", b"cp:")
                    command("cp /recovery-receipt /packages/.recovery.pending", b"cp:")
                    command("ln /packages/.recovery.stage /packages/recovery", b"ln:")
                else:
                    command("cat /packages/demo", b"hello package")
                    command("run /pkg.elf info demo", b"PKG: installed demo 1.0 (14 bytes)")
                    output = command("run /pkg.elf list", b"PKG: 1 verified package(s)")
                    assert b"PKG: installed demo 1.0 (14 bytes)" in output and b"untracked" not in output, output
                    command("run /pkg.elf remove demo", b"PKG: removed demo")
                    command("cat /packages/demo", b"not found")
                    command("run /pkg.elf info demo", b"no matching verified installation")
                    command("run /pkg.elf list", b"PKG: 0 verified package(s)")
                    command(f"run /pkg.elf install /second.pkg {pins['second.pkg']}",
                            b"PKG: installed demo 1.0")
                    command("cat /packages/demo", b"alternate payload")
                    command("run /pkg.elf info demo", b"PKG: installed demo 1.0 (18 bytes)")
                    command("writefile /packages/demo locally-edited", b"writefile: ok")
                    command("run /pkg.elf info demo", b"no matching verified installation")
                    command("run /pkg.elf list", b"PKG: 0 verified package(s)")
                    command("run /pkg.elf remove demo", b"package not removed")
                    command("cat /packages/demo", b"locally-edited")
                    command(f"run /pkg.elf recover /wrong.pkg {pins['wrong.pkg']}",
                            b"staging does not match pinned archive")
                    command("run /pkg.elf info recovery", b"no matching verified installation")
                    command("rm /packages/recovery", b"rm")
                    command("cp /recovery-data /packages/recovery", b"cp:")
                    command(f"run /pkg.elf recover /recovery.pkg {pins['recovery.pkg']}",
                            b"installation names already occupied")
                    command("cat /packages/recovery", b"recovery payload")
                    command("rm /packages/recovery", b"rm")
                    command("ln /packages/.recovery.stage /packages/recovery", b"ln:")
                    command(f"run /pkg.elf recover /recovery.pkg {pins['recovery.pkg']}",
                            b"PKG: recovered recovery 2.0")
                    command("run /pkg.elf info recovery", b"PKG: installed recovery 2.0 (17 bytes)")
                    command("run /pkg.elf remove recovery", b"PKG: removed recovery")
                    print("PASS staged package recovered after reboot without adopting unrelated files",
                          flush=True)
                print(f"PASS boot {boot_no}: package staging, publication and mutation", flush=True)
                g.send(b"poweroff\r")
                g.wait_for(b"System poweroff.", 30)
                assert g.process.wait(timeout=20) == 0
        print(f"PASS: {count} launches over two disk-only boots", flush=True)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--iso", type=Path, required=True)
    parser.add_argument("--logs", type=Path, required=True)
    parser.add_argument("--pins", type=Path, required=True)
    args = parser.parse_args()
    run(args.iso.resolve(), args.logs.resolve(), json.loads(args.pins.read_text()))
