#!/usr/bin/env python3
"""Run Stage 8 kernel self-tests serially in throwaway QEMU processes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import selectors
import shutil
import signal
import subprocess
import sys
import time


RESULT = re.compile(rb"^\[TEST\] === Results: (\d+) pass, (\d+) fail ===\r?$", re.M)
SCHED = re.compile(rb"^\[TEST\] test_sched_affinity_pin: pinned to CPU(\d+), PASS\r?$", re.M)
RECORD = re.compile(
    rb"^\[CONSOLE-RECORD\] writer=(\d+) cpu=(\d+) round=(\d+) "
    rb"payload=0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz end=(\d+)\r?$",
    re.M,
)
BOOT_ID = Path("/proc/sys/kernel/random/boot_id")
LIMIT = 8 * 1024 * 1024


def verify(data, cpus, expected, revision=None, title=None):
    groups = [(int(a), int(b)) for a, b in RESULT.findall(data)]
    if len(groups) != 6 or any(fail for _, fail in groups):
        raise ValueError(f"unexpected self-test failures: {groups}")
    if sum(count for count, _ in groups) != expected:
        raise ValueError(f"expected {expected} passes; got {groups}")
    if b"\nOS> " not in data or b"KERNEL PANIC" in data:
        raise ValueError("boot did not reach a healthy shell")
    required = {(cpu, cpu, rnd, rnd) for cpu in range(cpus) for rnd in range(24)}
    observed = [tuple(map(int, row)) for row in RECORD.findall(data)]
    if len(observed) != len(required) or set(observed) != required:
        raise ValueError(f"console stress records missing or duplicated: {len(observed)}")
    if cpus == 16:
        if b"[SMP] 15/15 AP(s) online" not in data:
            raise ValueError("not all secondary CPUs reported online")
        if b"[AP-SCHED] PREEMPTION TEST: OK\r\n" not in data or SCHED.findall(data) != [b"2"]:
            raise ValueError("secondary CPU wake or pinned execution did not pass")
    if revision is not None:
        stamped = re.findall(rb"^\[BOOT\] Source revision: (\S+)\r?$", data, re.M)
        if stamped != [revision.encode("ascii")]:
            raise ValueError(f"unexpected source revision: {stamped}")
    if title is not None and title.encode() + b"\r\n" not in data:
        raise ValueError("recovery shell title was not intact")
    return {"cpus": cpus, "passed": expected, "record_count": len(observed)}


def executable(pid):
    try:
        return Path(os.readlink(f"/proc/{pid}/exe")).name
    except OSError:
        return None


def require_headroom():
    mem = Path("/proc/meminfo").read_text()
    available = int(re.search(r"^MemAvailable:\s+(\d+)", mem, re.M)[1])
    if available < 6 * 1024**2:
        raise RuntimeError("less than 6 GiB host memory available")
    if any(executable(p.name) == "qemu-system-x86_64"
           for p in Path("/proc").iterdir() if p.name.isdigit()):
        raise RuntimeError("another QEMU is active; refusing to start a guest")


def run(kernel, cpus, log, timeout):
    require_headroom()
    host_boot = BOOT_ID.read_text()
    qemu = shutil.which("qemu-system-x86_64")
    if not qemu:
        raise RuntimeError("qemu-system-x86_64 was not found")
    args = [qemu, "-kernel", str(kernel), "-display", "none", "-monitor", "none",
            "-serial", "stdio", "-m", "1024" if cpus == 16 else "512",
            "-no-reboot", "-no-shutdown", "-nic", "none", "-device", "e1000"]
    if cpus == 16:
        args.extend(["-smp", "16", "-accel", "tcg,thread=multi"])
    data = bytearray()
    with log.open("xb") as f:
        p = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
        pidfd = os.pidfd_open(p.pid)
        try:
            with selectors.DefaultSelector() as sel:
                sel.register(p.stdout, selectors.EVENT_READ)
                end = time.monotonic() + timeout
                while time.monotonic() < end:
                    if not sel.select(1):
                        continue
                    block = os.read(p.stdout.fileno(), 65536)
                    if not block:
                        break
                    f.write(block)
                    f.flush()
                    data.extend(block)
                    if len(data) > LIMIT:
                        raise RuntimeError("serial output exceeded its bound")
                    if b"\nOS> " in data or b"KERNEL PANIC" in data:
                        break
        finally:
            try:
                if p.poll() is None:
                    if executable(p.pid) != "qemu-system-x86_64":
                        raise RuntimeError("refusing to stop a process that is not the spawned QEMU")
                    signal.pidfd_send_signal(pidfd, signal.SIGTERM)
                    try:
                        p.wait(8)
                    except subprocess.TimeoutExpired:
                        signal.pidfd_send_signal(pidfd, signal.SIGKILL)
                        p.wait(8)
            finally:
                os.close(pidfd)
    if BOOT_ID.read_text() != host_boot:
        raise RuntimeError("unexpected host boot identity change")
    return bytes(data)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel", type=Path)
    p.add_argument("--existing-log", type=Path)
    p.add_argument("--out", type=Path)
    p.add_argument("--cpus", type=int, choices=(1, 16), required=True)
    p.add_argument("--expected", type=int, required=True)
    p.add_argument("--revision")
    p.add_argument("--banner-title")
    p.add_argument("--timeout", type=int, default=240)
    a = p.parse_args()
    if a.revision and not re.fullmatch(r"[0-9a-f]{40}", a.revision):
        p.error("--revision must be a full lowercase Git SHA")
    if a.expected <= 0 or a.timeout <= 0:
        p.error("passes and timeout must be strictly positive")
    if a.existing_log is not None:
        if a.kernel is not None or a.out is not None:
            p.error("--existing-log cannot be combined with --kernel or --out")
        data = a.existing_log.read_bytes()
    else:
        if a.kernel is None or a.out is None:
            p.error("choose --existing-log or both --kernel and --out")
        kernel, out = a.kernel.resolve(strict=True), a.out.resolve()
        data = run(kernel, a.cpus, out, a.timeout)
    result = verify(data, a.cpus, a.expected, a.revision, a.banner_title)
    if a.kernel is not None:
        with a.kernel.open("rb") as f:
            result["kernel_sha256"] = hashlib.file_digest(f, "sha256").hexdigest()
    print(json.dumps(result, sort_keys=True), flush=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError) as e:
        print(f"FAIL: {e}", file=sys.stderr)
        sys.exit(1)
