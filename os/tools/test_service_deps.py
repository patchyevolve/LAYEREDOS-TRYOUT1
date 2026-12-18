"""Kill a ready provider by a cooperating fixture, verify its graph and isolation."""
import argparse
from pathlib import Path
import os
import shlex
import shutil
import subprocess
from test_bios_iso import Guest
from test_service_log_rotation import SECURE, VM, executable


class ServiceGuest(Guest):
    def send(self, data):
        if executable(self.process.pid) != "qemu-system-x86_64":
            raise RuntimeError("refusing non-guest input")
        return super().send(data)


def check_in_order(data, terms):
    for term in terms:
        assert term in data, (term, data[-3500:])
        _, data = data.split(term, 1)


def run(media,work,profiles,*,kernel=None,signed_vars=None):
    health = os.getenv("OPERTUR_DEPS_HEALTH") == "1"
    work.mkdir()
    template = work/"fresh.raw"
    if kernel or signed_vars:
        template=media
    else:
        with template.open("xb") as f:
            f.truncate(128 * 1024**2)
    ovmf = Path("/usr/share/edk2/ovmf")

    def guest(log,disk,cpu,media=None):
        if signed_vars:
            vars_path=work/f"trusted-vars-{cpu}.json"
            shutil.copyfile(signed_vars,vars_path)
            return VM(log,disk,vars_path,cpu,media)
        var, launch = work/f"vars-{cpu}.fd", work/f"qemu-{cpu}"
        qemu = shlex.quote(os.getenv("QEMU", "qemu-system-x86_64"))
        launch.write_text(f'#!/bin/sh\nexec {qemu} "$@" -smp {cpu} -cpu qemu64,+rdrand\n')
        launch.chmod(0o700)
        if kernel:
            return ServiceGuest(log, str(launch), disk, kernel=kernel, machine="q35", nvme=True,
                         memory=1024 if cpu == 16 else 512,
                         stay_on_shutdown=False, accel="tcg,thread=multi")
        shutil.copyfile(ovmf/"OVMF_VARS.fd", var)
        return ServiceGuest(log, str(launch), disk, media, nvme=True, nvme_serial="opertur-install",
                     firmware=(ovmf/"OVMF_CODE.fd", var), memory=1024 if cpu == 16 else 512,
                     stay_on_shutdown=False, accel="tcg,thread=multi")

    def command(g, line, marker=b""):
        g.send(line.encode() + b"\r")
        data = g.wait_for(b"OS> ", 55)
        assert marker in data, (line, data[-2500:])
        return data

    def trace(g):
        return command(g, "cat /tmp/deps.trace", b"start alpha")

    if not kernel and not signed_vars:
        with (work/"install.log").open("wb") as log, guest(log, template, 1, media) as g:
            g.wait_for(b"The highlighted entry", 100)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 360)

    for cpu in profiles:
        disk = work/f"run-{cpu}.raw"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, disk], check=True)
        logpath = work/f"run-{cpu}.log"
        with logpath.open("wb") as log, guest(log, disk, cpu) as g:
            boot = g.wait_for(b"[INIT] Started native PID 1", 175)
            if signed_vars:
                assert SECURE in boot,boot[-3000:]
            if kernel:
                assert b"[BOOT] Loader: direct/PVH" in boot
                assert b"[SFS] Mounted on 'nvme0'" in boot
            if cpu == 16:
                assert b"[SMP] 15/15 AP(s) online" in boot
            boot += g.wait_for(b"SERVICED: ready gamma", 85)
            # A startup message can divide the idle prompt; synchronize to
            # a command's actual output before waiting for a fresh prompt.
            g.send(b"echo DEPS_SHELL_READY\r")
            g.wait_for(b"\r\nDEPS_SHELL_READY\r\n", 35)
            g.wait_for(b"OS> ", 35)
            assert b"readiness timed out" not in boot, boot[-2600:]
            if health:
                # Failed heartbeat while the provider is still alive; only its
                # dependency subtree may be stopped. The fixture remains
                # responsive to normal service-group shutdown.
                command(g, "touch /tmp/deps.hang")
                g.wait_for(b"SERVICED: health timed out for alpha", 20)
                command(g, "rm /tmp/deps.hang")
                g.wait_for(b"SERVICED: ready gamma", 35)
                command(g, "touch /tmp/deps.hang")
                g.wait_for(b"SERVICED: skipped gamma (dependency unavailable)", 35)
                out = trace(g)
                check_in_order(out, [b"start gamma", b"stop gamma", b"stop beta",
                                     b"stop alpha", b"start alpha", b"ready alpha",
                                     b"start beta", b"ready beta", b"start gamma",
                                     b"ready gamma", b"stop gamma", b"stop beta",
                                     b"stop alpha"])
            else:
                command(g, "touch /tmp/deps.hold")
                command(g, "touch /tmp/deps.fail")
                # Observe the provider actually blocked, without sleeping against
                # its readiness budget (guest time can advance faster than host time).
                g.wait_for(b"DEPS-FIXTURE: alpha is held before readiness", 30)
                pre = trace(g)
                assert pre.count(b"start alpha") == 2, pre
                assert pre.count(b"start beta") == pre.count(b"start gamma") == 1, pre
                assert pre.count(b"start independent") == 1 and b"stop independent" not in pre, pre
                check_in_order(pre, [b"fail alpha", b"stop gamma", b"stop beta", b"start alpha"])
                command(g, "rm /tmp/deps.hold")
                g.wait_for(b"SERVICED: ready gamma", 50)
                command(g, "touch /tmp/deps.fail")
                g.wait_for(b"SERVICED: skipped gamma (dependency unavailable)", 85)
                out = trace(g)
                check_in_order(out, [b"fail alpha", b"stop gamma", b"stop beta", b"start alpha",
                                     b"ready alpha", b"start beta", b"ready beta", b"start gamma",
                                     b"ready gamma", b"fail alpha", b"stop gamma", b"stop beta"])
            assert out.count(b"start alpha") == out.count(b"start beta") == out.count(b"start gamma") == 2
            assert out.count(b"start independent") == 1 and b"stop independent" not in out
            command(g, "echo RECOVERY_OK", b"\r\nRECOVERY_OK\r\n")
            g.send(b"poweroff\r")
            end = g.wait_for(b"System poweroff.", 75)
            check_in_order(end, [b"SERVICED: requesting stop for independent",
                                 b"INIT: supervisor and console reaped", b"[POWER] Block cache synced"])
            assert g.process.wait(timeout=20) == 0
        whole = logpath.read_bytes()
        assert b"KERNEL PANIC" not in whole and b"PAGE FAULT" not in whole
        print(f"PASS {cpu} vCPU ({'health' if health else 'exit'}): reverse stop, fresh readiness, forward recovery, "
              "retry exhaustion, unaffected peer and recovery shell", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("media", type=Path, help="ISO, or raw fixture SFS with --kernel")
    parser.add_argument("work", type=Path)
    parser.add_argument("--kernel", type=Path, help="direct/PVH boot this built kernel")
    parser.add_argument("--signed-vars",type=Path,help="boot a signed disposable raw template with these OVMF variables")
    args=parser.parse_args()
    if args.kernel and args.signed_vars: parser.error("choose one boot method")
    raw = os.getenv("OPERTUR_DEPS_PROFILES", "1" if args.kernel else "1,16")
    if raw not in ("1", "16", "1,16"):
        parser.error("OPERTUR_DEPS_PROFILES must be 1, 16, or 1,16")
    run(args.media.resolve(), args.work.resolve(), [int(x) for x in raw.split(",")],
        kernel=args.kernel.resolve() if args.kernel else None,
        signed_vars=args.signed_vars.resolve() if args.signed_vars else None)
