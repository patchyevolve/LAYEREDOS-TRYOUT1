#!/usr/bin/env python3
"""Check repeated foreground program launches in isolated OPERtur QEMU guests."""

import argparse
import os
from pathlib import Path
import select
import shutil
import subprocess
import tempfile
import time

SHELL_PROMPT = b"OS> "
PROGRAMS = (
    ("hello-c.elf", b"=== ALL TESTS PASSED ==="),
    ("thread_test.elf", b"netns_test: PASS"),
    ("hello-dyn.elf", b"=== hello-dyn ALL TESTS PASSED ==="),
)


class Guest:
    def __init__(self, process, log):
        self.process = process
        self.log = log
        self.pending = b""

    def read_prompt(self, timeout):
        end = time.monotonic() + timeout
        while True:
            at = self.pending.find(SHELL_PROMPT)
            if at >= 0:
                out = self.pending[:at]
                self.pending = self.pending[at + len(SHELL_PROMPT):]
                return out
            remaining = end - time.monotonic()
            if remaining <= 0 or not select.select([self.process.stdout], [], [], remaining)[0]:
                raise RuntimeError("timed out waiting for serial shell prompt")
            chunk = os.read(self.process.stdout.fileno(), 65536)
            if not chunk:
                raise RuntimeError(f"QEMU exited before prompt (status {self.process.poll()})")
            self.log.write(chunk)
            self.pending += chunk
            if len(self.pending) > 1024 * 1024:
                raise RuntimeError("guest produced excessive serial output without a prompt")

    def run_program(self, program, expected, allow_veth_exhaustion):
        self.process.stdin.write(f"run /{program}\r".encode())
        self.process.stdin.flush()
        output = self.read_prompt(15)
        fatal = (b"FAIL:", b"PAGE FAULT", b"[PANIC]")
        failures = (b"SOME TESTS FAILED", b": FAIL") + fatal
        if expected in output and not any(x in output for x in failures):
            return False

        # Two veth pairs per full threading demo fill the eight slots after
        # four runs. Keep checking all process tests and shell return even
        # when explicitly allowing this separate, known netns failure.
        lifecycle = (b"fork_test: PASS", b"pipe_test: PASS", b"dup2_test: PASS",
                     b"mmap_test: PASS", b"mprotect_test: PASS", b"fcntl_test: PASS",
                     b"clone_test: PASS", b"file_mmap_test: PASS")
        veth_errors = (b"veth_pair: FAIL", b"veth_pair(2): FAIL")
        remaining = output.replace(veth_errors[0], b"").replace(veth_errors[1], b"")
        if (allow_veth_exhaustion and program == "thread_test.elf"
                and all(marker in output for marker in lifecycle)
                and b"--- netns_test ---" in output and any(x in output for x in veth_errors)
                and b"SOME TESTS FAILED" in output
                and b": FAIL" not in remaining and not any(x in output for x in fatal)):
            return True
        raise RuntimeError(f"{program} did not pass:\n{output[-1500:]!r}")


def check(args, mode, tempdir):
    cmd = [
        args.qemu, "-accel", args.accel, "-machine", "pc", "-smp", str(args.smp),
        "-m", "512M", "-kernel", str(args.kernel), "-display", "none",
        "-serial", "stdio", "-monitor", "none", "-nic", "none",
        "-no-reboot", "-no-shutdown",
    ]
    if mode == "ata":
        image = tempdir / "guest.sfs"
        shutil.copyfile(args.image, image)
        cmd += ["-drive", f"file={image},format=raw,if=ide"]
    dest = args.logs if args.logs else tempdir
    logfile = dest / f"relaunch-{args.accel}-{args.smp}cpu-{mode}.log"
    with logfile.open("w+b") as log:
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, bufsize=0)
        label = "boot"
        try:
            guest = Guest(p, log)
            boot = guest.read_prompt(35)
            marker = (b"[SFS] Mounted on 'ata0'" if mode == "ata"
                      else b"[SFS] Mounted on 'ramdisk'")
            if marker not in boot:
                raise RuntimeError(f"guest did not mount expected {mode} root")

            limited = 0
            for round_no in range(1, args.rounds + 1):
                for program, expected in PROGRAMS:
                    label = f"round {round_no}, {program}"
                    limited += guest.run_program(program, expected,
                                                 args.allow_veth_exhaustion and round_no > 4)
            print(f"PASS: {mode} root, {args.accel}, {args.smp} vCPU, "
                  f"{args.rounds} rounds ({args.rounds * len(PROGRAMS)} launches); "
                  f"{limited} threading demos hit the separate veth limit", flush=True)
        except (OSError, RuntimeError) as exc:
            log.seek(max(log.tell() - 2200, 0))
            print(log.read().decode(errors="replace"))
            raise RuntimeError(f"{mode} root at {label}: {exc}") from exc
        finally:
            if p.poll() is None:
                p.terminate()
            try:
                p.wait(3)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
            p.stdin.close()
            p.stdout.close()


def main():
    build = Path(__file__).resolve().parent.parent / "build"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, default=build / "kernel.elf")
    parser.add_argument("--image", type=Path, default=build / "root.sfs")
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--rounds", type=int, default=1)
    parser.add_argument("--allow-veth-exhaustion", action="store_true",
                        help="after four rounds, report the known veth limit separately "
                             "while still requiring every process/stack subtest to pass")
    parser.add_argument("--smp", type=int, default=1)
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--mode", choices=("ram", "ata", "both"), default="both")
    parser.add_argument("--logs", type=Path)
    args = parser.parse_args()
    if args.rounds < 1 or args.smp < 1:
        parser.error("--rounds and --smp must be positive")
    if args.logs:
        args.logs.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix="opertur-relaunch-") as tmp:
            modes = ("ram", "ata") if args.mode == "both" else (args.mode,)
            for mode in modes:
                check(args, mode, Path(tmp))
    except (OSError, RuntimeError) as exc:
        parser.exit(1, f"FAIL: {exc}\n")


if __name__ == "__main__":
    main()
