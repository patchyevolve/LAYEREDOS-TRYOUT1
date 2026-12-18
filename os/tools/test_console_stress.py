#!/usr/bin/env python3
"""Run the instrumented multiboot kernel and inspect its raw serial records."""
import argparse
import re
from pathlib import Path
import pexpect

p = argparse.ArgumentParser()
p.add_argument("kernel", type=Path)
p.add_argument("--cpus", type=int, choices=(1, 16), default=16)
a = p.parse_args()
with Path(f"stress-{a.cpus}.log").open("wb") as log, pexpect.spawn(
    "qemu-system-x86_64", ["-kernel", str(a.kernel.resolve()), "-nographic",
    "-accel", "tcg,thread=multi", "-m", "1024", "-smp", str(a.cpus),
    "-cpu", "qemu64,+rdrand", "-no-reboot", "-no-shutdown", "-nic", "none",
    "-device", "e1000"], echo=False, timeout=150,
) as g:
    g.logfile_read = log
    g.expect_exact(f"[CONSOLE-RECORDS-DONE] {a.cpus} x 24".encode())
    g.expect_exact(b"Starting shell...", timeout=140)
    g.send(b"\x01x")
    g.expect(pexpect.EOF, timeout=20)

data = Path(f"stress-{a.cpus}.log").read_bytes()
lines = [line.rstrip(b"\r") for line in data.split(b"\n")]
want = set()
for cpu in range(a.cpus):
    for i in range(24):
        want.add((f"[CONSOLE-RECORD] writer={cpu} cpu={cpu} round={i} "
                  f"payload=0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz end={i}").encode())
seen = [line for line in lines if b"[CONSOLE-RECORD]" in line]
assert len(seen) == len(want) and set(seen) == want, (
    "lost, split or duplicate console records", len(seen), len(want), sorted(want - set(seen))[:5])
long_line = b"[CONSOLE-LONG] " + bytes(97 + i % 26 for i in range(700)) + b" end"
assert lines.count(long_line) == 1, "long line truncated or corrupted"
results = re.findall(rb"Results: (\d+) pass, (\d+) fail", data)
assert len(results) == 6 and not any(int(f) for _, f in results), results
assert b"KERNEL PANIC" not in data and b"[FAIL]" not in data
print(f"PASS {len(want)} intact pinned-writer records on {a.cpus} CPU(s), 700-byte payload, "
      f"{sum(int(n) for n,_ in results)} kernel self-tests")
