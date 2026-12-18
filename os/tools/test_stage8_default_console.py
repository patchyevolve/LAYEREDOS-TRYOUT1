#!/usr/bin/env python3
"""Default native console qualification on isolated 2 GiB Secure Boot disks."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import SFS_MAGIC, SFS_MAGIC_OWNERS, build_boot_sfs
import mk_uefi_disk
from stage8_init_image import native_init_seed
from test_secure_diag import store_with_test_certificate
from test_uefi_diag import QMP
from test_guest_console import recover_guest
from test_service_log_rotation import OVMF, SECURE, VM

USER, RECOVERY = b"USER> ", b"OS> "


def command(vm, line, expected, prompt=USER):
    vm.send(line + b"\r")
    log = vm.wait_for(prompt, 60)
    assert expected in log, (line, log[-1500:])


def check_history(vm):
    def expect(line, marker):
        command(vm, line, marker)

    expect(b"history", b"\r\nhistory: empty\r\n")
    expect(b"version", b"OPERtur userspace console")
    expect(b"pwd", b"\r\n/\r\n")
    expect(b"\x1b[A\x1b[A", b"OPERtur userspace console")
    expect(b"ls /discarded-draft\x1b[A\x1b[B", b"ls: cannot access path")
    expect(b"\x1b[A" + b"\x7f"*len(b"ls /discarded-draft") + b"id", b"uid=0 gid=0")
    vm.send(b"touch canceled-history\x03")
    assert b"^C" in vm.wait_for(USER, 45)
    expect(b"ls canceled-history", b"ls: cannot access path")
    expect(b"echo history-omitted-marker", b"\r\nhistory-omitted-marker\r\n")
    vm.send(b"history\r")
    history = vm.wait_for(USER, 45)
    assert b"\r\nversion\r\n" in history and b"\r\nid\r\n" in history, history
    assert b"touch canceled-history" not in history and b"history-omitted-marker" not in history, history
    for i in range(18):
        expect(f"ls /history-fixture-{i:02}".encode(), b"ls: cannot access path")
    vm.send(b"history\r")
    cap = vm.wait_for(USER, 45)
    assert cap.count(b"\r\nls /history-fixture-") == 16, cap
    assert b"fixture-00" not in cap and b"fixture-01" not in cap and b"fixture-17" in cap, cap
    expect(b"history -c", b"history -c")
    expect(b"\x1b[Ahistory", b"\r\nhistory: empty\r\n")

def check_keyboard_history(vm, address):
    """QMP keys enter the emulated PS/2 controller, not the UART."""
    command(vm, b"history -c", b"history -c")
    command(vm, b"pwd", b"\r\n/\r\n")
    with QMP(address) as qmp:
        def key(name):
            vm.check_guest()
            qmp.execute("send-key", keys=[{"type": "qcode", "data": name}], **{"hold-time": 50})

        key("up")
        vm.wait_for(b"pwd", 45)
        key("ret")
        history = vm.wait_for(USER, 45)
        assert b"\r\n/\r\n" in history, history
        vm.send(b"ls /keyboard-draft")
        vm.wait_for(b"ls /keyboard-draft", 45)
        key("up")
        vm.wait_for(b"pwd", 45)
        key("down")
        vm.wait_for(b"ls /keyboard-draft", 45)
        key("ret")
        assert b"ls: cannot access path" in vm.wait_for(USER, 45)
    print("PASS emulated PS/2 Up/Down, Enter and pending serial draft", flush=True)


def poweroff(vm):
    vm.send(b"poweroff\r")  # VM.send checks the child executable.
    vm.wait_for(b"[POWER] Block cache synced", 80)
    vm.wait_for(b"System poweroff.", 40)
    assert vm.process.wait(15) == 0


def test(build, out):
    out.mkdir()
    key, cert, seed = (out/f for f in ("vm.key", "vm.pem", "seed.json"))
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes",
                    "-days", "3", "-sha256", "-subj", "/CN=OPERtur disposable native console/",
                    "-keyout", str(key), "-out", str(cert)], check=True)
    store_with_test_certificate(OVMF/"vars.secboot.json", subprocess.check_output(
        ["openssl", "x509", "-in", str(cert), "-outform", "der"]), seed)

    files = native_init_seed(build)
    files[".ls-gate-hidden"] = b"hidden fixture\n"
    files["init.default"] += b"hello /hello-dyn.elf - 0\n"
    for name in ("console-signal", "pipe-lifetime", "recovery-stdio"):
        files[name + ".elf"] = (build/(name + "-c.elf")).read_bytes()

    def disk(name, extra, signed, magic=SFS_MAGIC, directories=None):
        root, raw = out/f"{name}.sfs", out/f"{name}.raw"
        build_boot_sfs(build, root, extra, total_blocks=8192, format_magic=magic, directories=directories)
        mk_uefi_disk.DISK_BYTES = 2 * 1024**3
        mk_uefi_disk.build_uefi_disk(None, root, raw, None, signed_efi=signed)
        return raw

    unsigned, signed = out/"unsigned.efi", out/"signed.efi"
    try:
        native_loader(build/"kernel-uefi.elf", unsigned, "DISK")
        sign(unsigned, cert, key, signed)
        template = disk("default", files, signed)
        broken = disk("failed-console", {**files, "session-console.elf":
                      (build/"console-failure-c.elf").read_bytes()}, signed)
        login = {**files, "init.login": b"required\n",
                 "etc/rc": b"echo SEALED_RC_WAS_EXECUTED\n"}
        no_login = disk("missing-login", login, signed, SFS_MAGIC_OWNERS)
        failed_login = disk("failed-login", {**login, "login-console.elf":
                            (build/"console-failure-c.elf").read_bytes()}, signed, SFS_MAGIC_OWNERS)
        handoff = disk("login-handoff", {**login, "root-fixture": b"test data",
                       "login-console.elf": (build/"login-handoff-test-c.elf").read_bytes()},
                       signed, SFS_MAGIC_OWNERS, {"home/fixture": (1001, 1002, 0o700)})
    finally:
        key.unlink()

    def start(name, path, cpus, *, ethernet=False, keyboard_qmp=None):
        variables = out/f"{name}.json"
        shutil.copyfile(seed, variables)
        return VM((out/f"{name}.log").open("xb"), path, variables, cpus,
                  ethernet=ethernet, keyboard_qmp=keyboard_qmp)

    for cpu in (1, 16):
        scratch = out/f"native-{cpu}.raw"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", template, scratch], check=True)
        address = os.path.relpath(out/f"keyboard-{cpu}.sock")
        with start(f"boot-{cpu}", scratch, cpu, ethernet=cpu == 1,
                   keyboard_qmp=address) as vm, vm.log:
            vm.wait_for(SECURE, 160)
            boot = vm.wait_for(b"type recovery for the kernel shell", 160)
            assert b"INIT: ready as PID 1" in boot
            if cpu == 16:
                assert b"[SMP] 15/15 AP(s) online" in boot
            vm.wait_for(USER, 35)
            # Prompt and the one-shot service can appear in either order.
            # Wait for the service before asserting exact prompt output.
            ready = b"INIT: supervisor exited 0; remaining as reaper"
            if ready not in (out/f"boot-{cpu}.log").read_bytes():
                vm.wait_for(ready, 60)
            check_history(vm)
            check_keyboard_history(vm, address)
            command(vm, b"help", b"logread")
            command(vm, b'cp /.ls-gate-hidden "native copy"', b'native copy')
            command(vm, b'cat "native copy"', b"\r\nhidden fixture\r\n")
            command(vm, b'cp /hello-dyn.elf "native copy"', b"refusing overwrite")
            command(vm, b'rm "native copy"', b'rm "native copy"')
            command(vm, b'ls "native copy"', b"ls: cannot access path")
            command(vm, b"id", b"uid=0 gid=0 euid=0 egid=0")
            command(vm, b"net configure", b"Usage: net status")
            vm.send(b"net status\r")
            network = vm.wait_for(USER, 35)
            assert b"IPv4: " in network and b"IPv4: unavailable" not in network, network
            assert b"lo: up mtu=1500 mac=00:00:00:00:00:00" in network, network
            if cpu == 1:
                assert b"eth0: up mtu=1500 mac=52:54:00:12:34:56" in network, network
            else:
                assert b"eth0:" not in network, network
            command(vm, b"mkdir -p rejected-dir", b"Usage: mkdir")
            command(vm, b"ls /rejected-dir", b"ls: cannot access path")
            command(vm, b'''echo left "" right''', b"\r\nleft  right\r\n")
            command(vm, b'mkdir "space folder"', b'mkdir "space folder"')
            command(vm, b"cd 'space folder'", b"cd 'space folder'")
            command(vm, b"pwd", b"\r\n/space folder\r\n")
            command(vm, b"touch joined\\ file 'two 'parts", b"touch joined\\ file")
            command(vm, b"ls", b"\r\njoined file\r\n")
            command(vm, b"ls", b"\r\ntwo parts\r\n")
            command(vm, b'mkdir premature "unfinished', b"unterminated quote or escape")
            command(vm, b"mkdir premature \\", b"unterminated quote or escape")
            command(vm, b"ls premature", b"ls: cannot access path")
            command(vm, b"echo " + b"x " * 16, b"too many arguments")
            command(vm, b"mkdir overlong " + b"x" * 290, b"line too long")
            command(vm, b"ls overlong", b"ls: cannot access path")
            command(vm, b"cd", b"cd")
            command(vm, b"rmdir /proc", b"rmdir: cannot remove /proc")
            command(vm, b"ls /proc/version", b"\r\n/proc/version\r\n")
            command(vm, b"mkdir /tmp/removal-fixture", b"mkdir /tmp/removal-fixture")
            command(vm, b"rmdir /tmp/removal-fixture/", b"rmdir /tmp/removal-fixture/")
            command(vm, b"ls /tmp/removal-fixture", b"ls: cannot access path")
            command(vm, b"mkdir cli-drafts", b"mkdir cli-drafts")
            command(vm, b"cd cli-drafts", b"cd cli-drafts")
            command(vm, b"pwd", b"\r\n/cli-drafts\r\n")
            command(vm, b"touch -- -draft", b"touch -- -draft")
            command(vm, b"ls", b"\r\n-draft\r\n")
            command(vm, b"touch .", b"touch: cannot create .")
            command(vm, b"cd", b"cd")
            command(vm, b"pwd", b"\r\n/\r\n")
            for invocation in (b"ls", b"ls /", b"ls ."):
                vm.send(invocation + b"\r")
                listing = vm.wait_for(USER, 60)
                assert b"\r\nhello-dyn.elf\r\n" in listing and b".ls-gate-hidden" not in listing, listing
            command(vm, b"ls -a /", b"\r\n.ls-gate-hidden\r\n")
            command(vm, b"ls hello-dyn.elf", b"\r\nhello-dyn.elf\r\n")
            command(vm, b"ls /path-not-present", b"ls: cannot access path")
            command(vm, b"ls -z", b"Usage: ls")
            command(vm, b"ls /proc", b"\r\nversion\r\n")
            command(vm, b"run /hello-c.elf", b"=== ALL TESTS PASSED ===")
            command(vm, b"run /pipe-lifetime.elf", b"PIPE LIFETIME PASS")
            vm.send(b"run /console-signal.elf\r")
            vm.wait_for(b"FOREGROUND TEST READY", 35)
            vm.send(b"\x03")
            assert b"FOREGROUND CHILD HANDLED SIGINT" in vm.wait_for(USER, 35)
            vm.send(b"\x03")
            assert b"^C" in vm.wait_for(USER, 45)
            command(vm, b"version", b"OPERtur userspace console")
            # Init launches the shell and the supervisor independently.
            # A prompt does not imply that the one-shot writer has finished.
            if b"INIT: supervisor exited 0; remaining as reaper" not in (
                    out/f"boot-{cpu}.log").read_bytes():
                vm.wait_for(b"INIT: supervisor exited 0; remaining as reaper", 60)
            command(vm, b"logread", b"hello-dyn ALL TESTS PASSED")
            vm.send(b"echo PROFILE_RECOVERY_READY\r")
            vm.wait_for(b"\r\nPROFILE_RECOVERY_READY\r\n", 45)
            recover_guest(vm)
            command(vm, b"echo KERNEL_RECOVERY_WORKS", b"\r\nKERNEL_RECOVERY_WORKS\r\n", RECOVERY)
            vm.send(b"run /recovery-stdio.elf\r")
            banner=vm.wait_for(b"RECOVERY STDIN READY",45)
            assert b"RECOVERY STDOUT PASS" in banner and b"RECOVERY STDERR PASS" in banner
            vm.send(b"q\r")
            assert b"RECOVERY STDIN PASS" in vm.wait_for(RECOVERY,45)
            vm.send(b"run /console-signal.elf\r")
            vm.wait_for(b"FOREGROUND TEST READY",45)
            vm.send(b"\x03")
            assert b"FOREGROUND CHILD HANDLED SIGINT" in vm.wait_for(RECOVERY,45)
            command(vm, b"rm /init.console", b"rm /init.console", RECOVERY)
            command(vm, b"cat /init.console", b"not found", RECOVERY)
            poweroff(vm)

        with start(f"optout-{cpu}", scratch, cpu) as vm, vm.log:
            vm.wait_for(SECURE, 160)
            vm.wait_for(b"SERVICED: finished successfully", 160)
            vm.send(b"echo OPT_OUT_PERSISTED\r")
            result = vm.wait_for(b"\r\nOPT_OUT_PERSISTED\r\n", 45)
            assert USER not in result
            vm.wait_for(RECOVERY, 30)
            poweroff(vm)
        assert USER not in (out/f"optout-{cpu}.log").read_bytes()
        print(f"PASS {cpu} vCPU: normal console, foreground Ctrl+C, logread, recovery and cold opt-out", flush=True)

    with start("abnormal", broken, 1) as vm, vm.log:
        vm.wait_for(SECURE, 160)
        vm.wait_for(b"CONSOLE FAILURE FIXTURE CLAIMED", 160)
        vm.send(b"die\r")
        vm.wait_for(b"Recovery console restored.", 60)
        vm.wait_for(RECOVERY, 40)
        command(vm, b"echo RECOVERY_AFTER_FAILURE", b"\r\nRECOVERY_AFTER_FAILURE\r\n", RECOVERY)
        command(vm, b"version", b"OPERtur/TRY1 OS", RECOVERY)
        command(vm, b"meminfo", b"Memory Usage:", RECOVERY)
        command(vm, b"df", b"nvme0p2", RECOVERY)
        poweroff(vm)
    data = (out/"abnormal.log").read_bytes()
    assert b"INIT: console service exited 42" in data, data[-2000:]
    print("PASS console abnormal exit: PID 1 reaped status 42 and kernel recovery took over", flush=True)

    for cpu, target, label in ((1, no_login, "locked-missing"), (16, failed_login, "locked-exit")):
        with start(label, target, cpu) as vm, vm.log:
            vm.wait_for(SECURE, 160)
            if target == failed_login:
                vm.wait_for(b"CONSOLE FAILURE FIXTURE CLAIMED", 160)
                vm.send(b"die\r")
            vm.wait_for(b"privileged console remains locked.", 100)
            vm.wait_for(RECOVERY, 40)
            command(vm, b"run /hello-c.elf", b"Unavailable in read-only boot recovery.", RECOVERY)
            command(vm, b"version", b"OPERtur/TRY1 OS", RECOVERY)
            poweroff(vm)
        data = (out/f"{label}.log").read_bytes()
        before, separator, after = data.partition(b"OPERtur read-only boot recovery.")
        assert separator and RECOVERY not in before, data[-2000:]
        assert b"Unavailable in read-only boot recovery." in after
        assert USER not in data and b"SEALED_RC_WAS_EXECUTED" not in data
        print(f"PASS {cpu} vCPU: {label} stays diagnostics-only", flush=True)

    with start("handoff", handoff, 16) as vm, vm.log:
        vm.wait_for(SECURE, 160)
        vm.wait_for(b"LOGIN TTY ISOLATION PASS", 160)
        vm.wait_for(b"CREDENTIAL HANDOFF PASS", 30)
        vm.wait_for(b"privileged console remains locked.", 60)
        vm.wait_for(RECOVERY, 40)
        poweroff(vm)
    print("PASS console drops real/effective UID and GID, clears caps, closes old FDs and writes as owner", flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("out", type=Path)
    args = p.parse_args()
    test(Path("build").resolve(), args.out.resolve())
