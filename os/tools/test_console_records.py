#!/usr/bin/env python3
"""Check console records on a disposable, installed Secure Boot VM."""
import argparse
import re
from pathlib import Path

import pexpect

p = argparse.ArgumentParser()
p.add_argument("revision")
p.add_argument("--baseline", action="store_true")
p.add_argument("--trial", action="store_true")
p.add_argument("--panic", action="store_true")
p.add_argument("--rounds", type=int, default=3)
a = p.parse_args()

boot_lines = (
    rb"\[NET\] NIC poll thread created",
    rb"\[NET\] NIC poll thread started",
    rb"\[NET\] TCP listening on port 80",
    rb"\[NET\] IPv6 TCP listening on port 9",
    rb"\[NET\] UDP echo server thread created",
    rb"\[UDP\] Echo server running on port 9999 \(IPv4\+IPv6\)",
    rb"\[NET\] NIC: (?:FD|HD) (?:LINK_UP|LINK_DOWN) SPEED=\d+M TPT=\d+ GPRC=\d+",
)

def expect(g, literal, timeout=90):
    return g.expect_exact(literal, timeout=timeout)

def boot(path):
    with path.open("wb") as log, pexpect.spawn(
        "/usr/bin/bash", ["launch.sh", "boot"], echo=False, timeout=140,
        dimensions=(48, 160),
    ) as g:
        g.logfile_read = log
        expect(g, b"native UEFI (Secure Boot enforced by loader)")
        expect(g, b"[BOOT] Source revision: " + a.revision.encode())
        expect(g, b"[SMP] 15/15 AP(s) online")
        expect(g, b"Try version or help.")
        expect(g, b"ready as PID 1")
        if a.trial and path.name == "console-0.log":
            expect(g, b"Native PID 1 confirmed trial; new slot active.")
        if a.baseline:
            g.send(b"poweroff\r")
            expect(g, b"System poweroff.")
            expect(g, pexpect.EOF, 20)
            return
        # Edit a typo using backspace, then make sure the prompt and exact
        # revision are delivered intact, not just present in the boot banner.
        g.send(b"versiox\x7fn\r")
        expect(g, b"Source revision: " + a.revision.encode())
        expect(g, b"\r\nOS> ")
        g.send(b"run /hello-dyn.elf\r")
        expect(g, b"=== hello-dyn ALL TESTS PASSED ===")
        expect(g, b"\r\nOS> ")
        g.send(b"cat /update-proof\r")
        expect(g, b"UPDATE_PRESERVES_OPER_DATA")
        expect(g, b"\r\nOS> ")
        if a.panic and path.name == f"console-{a.rounds - 1}.log":
            g.send(b"fault\r")
            expect(g, b"Select [1-2]: ")
            g.send(b"2")
            expect(g, b"Triggering kernel page fault")
            expect(g, b"====== KERNEL PANIC ======")
            expect(g, b"====== KMSG DUMP ======")
            expect(g, b"System reboot.", 60)
        else:
            g.send(b"poweroff\r")
            expect(g, b"System poweroff.")
        expect(g, pexpect.EOF, 25)
        g.close()
        assert g.exitstatus == 0, g.exitstatus

for i in range(a.rounds):
    path = Path(f"{'before' if a.baseline else 'console'}-{i}.log")
    boot(path)
    # Restrict assertion to pre-shell boot; a panic can replay the ring.
    data = path.read_bytes().split(b"Try version or help.")[0]
    lines = [line.rstrip(b"\r") for line in data.split(b"\n")]
    bad = [pattern for pattern in boot_lines if
           sum(re.fullmatch(pattern, line) is not None for line in lines) != 1]
    if a.baseline:
        print("BASELINE", path.name, f"{len(bad)} split or missing expected boot lines", flush=True)
    else:
        assert not bad, (path.name, bad)
        print("PASS", path.name, "7 intact network records, editable prompt, exact build, app and disk data", flush=True)
