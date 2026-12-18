"""Cold-boot a production-like Stage 8 development image, not fixture ELF programs."""
from argparse import ArgumentParser
from pathlib import Path
import hashlib
import shutil
import tempfile
from test_bios_iso import Guest

OVMF = Path("/usr/share/edk2/ovmf")


def test(iso, logs, cpus, tcg_single=False, native_init=False, integrity=False):
    logs.mkdir(parents=True, exist_ok=True)
    print(f"ISO {hashlib.file_digest(iso.open('rb'), 'sha256').hexdigest()}; "
          f"QEMU TCG ({'single-threaded' if tcg_single else 'default'}), UEFI, NVMe, 512 MiB RAM, {cpus} vCPU(s)", flush=True)
    with tempfile.TemporaryDirectory(prefix="opertur-stage8-profile-") as tmp:
        folder = Path(tmp)
        disk, varsfile, qemu = (folder / x for x in ("disk.raw", "vars.fd", "qemu-profile"))
        with disk.open("wb") as f:
            f.truncate(256 * 1024 ** 2)
        # Install with the known-safe single vCPU. Boot the resulting disk with
        # either profile, changing only CPU count and without a NIC.
        qemu.write_text("#!/usr/bin/env python3\nimport os, sys\n"
                        "args = sys.argv[1:]\n"
                        f"args[args.index('-smp') + 1] = '{cpus}'\n"
                        f"args[args.index('-accel') + 1] = {'tcg,thread=single' if tcg_single else 'tcg'!r}\n"
                        "os.execvp('qemu-system-x86_64', ['qemu-system-x86_64', *args])\n")
        qemu.chmod(0o700)

        def guest(log, media=None):
            shutil.copyfile(OVMF / "OVMF_VARS.fd", varsfile)
            command = "qemu-system-x86_64" if media else str(qemu)
            return Guest(log, command, disk, media, nvme=True, nvme_serial="opertur-install",
                         memory=512, firmware=(OVMF / "OVMF_CODE.fd", varsfile),
                         stay_on_shutdown=False)

        def command(g, line, expect):
            g.send(line.encode() + b"\r")
            out = g.wait_for(b"OS> ", 90)
            assert expect in out, out[-3500:]
            return out

        def shutdown(g):
            g.send(b"poweroff\r")
            g.wait_for(b"System poweroff.", 30)
            assert g.process.wait(timeout=20) == 0

        with (logs / "install.log").open("wb") as log, guest(log, iso) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 300)

        for no in (1, 2):
            path = logs / f"cold-{no}.log"
            with path.open("wb") as log, guest(log) as g:
                g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 100)
                g.wait_for(b"OS> ", 45)
                command(g, "cat /stage8-build.txt", b"OPERtur Stage 8 development build")
                command(g, "run /not-installed.elf", b"not found")
                command(g, "run /hello-c.elf", b"=== ALL TESTS PASSED ===")
                command(g, "run /hello-dyn.elf", b"=== hello-dyn ALL TESTS PASSED ===")
                command(g, "run /pkg.elf", b"TRUSTED_SHA256")
                if no == 1:
                    command(g, 'writefile /services.conf "hello /hello-dyn.elf - 0"', b"writefile: ok")
                    command(g, "run /serviced.elf", b"SERVICED: finished successfully")
                    command(g, "writefile /profile-persistence bringup", b"writefile: ok")
                    if integrity:
                        command(g, "run /nvme-integrity.elf", b"NVME-INTEGRITY WRITE PASS")
                else:
                    command(g, "cat /profile-persistence", b"bringup")
                    if integrity:
                        command(g, "run /nvme-integrity.elf check", b"NVME-INTEGRITY COLD PASS")
                    command(g, "cat /services.log", b"hello-dyn ALL TESTS PASSED")
                    if native_init:
                        command(g, 'writefile /etc/init.conf "hello /hello-dyn.elf - 0"', b"writefile: ok")
                        command(g, "writefile /init.autostart enabled", b"writefile: ok")
                        command(g, "writefile /init.events enabled", b"writefile: ok")
                shutdown(g)
            log_bytes = path.read_bytes()
            assert all(marker not in log_bytes for marker in (b"[PANIC]", b"PAGE FAULT", b"stopped: completion deadline")), log_bytes[-3500:]
            print(f"PASS cold boot {no}: programs, service runner, package tool and storage", flush=True)


        if native_init:
            for phase in ("native-init", "invalid-init", "recovery"):
                path = logs / f"{phase}.log"
                with path.open("wb") as log, guest(log) as g:
                    if phase == "native-init":
                        g.wait_for(b"INIT: ready as PID 1", 90)
                        g.wait_for(b"SERVICED: finished successfully", 60)
                        g.wait_for(b"INIT: supervisor exited 0; remaining as reaper", 25)
                        # The recovery prompt may have arrived before service
                        # completion. Send only after that completion, then
                        # verify its output rather than relying on prompt order.
                        g.send(b"version\r")
                        g.wait_for(b"OPERtur", 30)
                        g.wait_for(b"OS> ", 30)
                        command(g, "cat /services.log", b"hello-dyn ALL TESTS PASSED")
                        g.send(b'writefile /etc/init.conf "cycle /hello-dyn.elf cycle 0"\r')
                        g.wait_for(b"writefile: ok", 25)
                        g.wait_for(b"OS> ", 25)
                    elif phase == "invalid-init":
                        g.wait_for(b"INIT: ready as PID 1", 90)
                        out = g.wait_for(b"INIT: supervisor exited 1; remaining as reaper", 40)
                        assert b"invalid configuration" in out and b"starting cycle" not in out, out
                        g.send(b"rm /init.autostart\r")
                        g.wait_for(b"OS> ", 25)
                        command(g, "cat /init.autostart", b"not found")
                    else:
                        assert b"INIT: ready as PID 1" not in g.wait_for(b"OS> ", 90)
                        command(g, "cat /profile-persistence", b"bringup")
                    shutdown(g)
                log_bytes = path.read_bytes()
                assert all(marker not in log_bytes for marker in (b"[PANIC]", b"PAGE FAULT", b"stopped: completion deadline")), log_bytes[-3500:]
                if phase == "native-init":
                    assert b"INIT: observed process " in log_bytes
                if phase == "recovery":
                    assert b"INIT: ready as PID 1" not in log_bytes
                print(f"PASS {phase} on exact development ISO", flush=True)


if __name__ == "__main__":
    p = ArgumentParser(description=__doc__)
    p.add_argument("--iso", required=True, type=Path)
    p.add_argument("--logs", required=True, type=Path)
    p.add_argument("--cpus", required=True, type=int, choices=(1, 2))
    p.add_argument("--tcg-single", action="store_true")
    p.add_argument("--native-init", action="store_true", help="include valid, invalid and opt-out native init boots")
    p.add_argument("--integrity", action="store_true", help="byte-check a 384 KiB disposable storage fixture")
    a = p.parse_args()
    test(a.iso.resolve(), a.logs.resolve(), a.cpus, a.tcg_single, a.native_init, a.integrity)
