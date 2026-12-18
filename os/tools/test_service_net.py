#!/usr/bin/env python3
"""Connect an installed OPERtur guest to a controlled host-loopback fixture."""
from argparse import ArgumentParser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread
import shutil
import socket
import tempfile

from test_bios_iso import Guest

OVMF = Path("/usr/share/edk2/ovmf")


class Fixture(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != "/stage8-fixture":
            self.send_error(404)
            return
        body = b"OPERtur service fixture\n"
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)


def run(iso, logs, close_only=False):
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opertur-service-net-") as td:
        work = Path(td)
        disk, variables = work / "disk.raw", work / "vars.fd"
        disk.touch()
        with disk.open("r+b") as f:
            f.truncate(48 * 1024 ** 2)

        def guest(log, media=None, qemu="qemu-system-x86_64"):
            shutil.copyfile(OVMF / "OVMF_VARS.fd", variables)
            return Guest(log, qemu, disk, media, nvme=True, nvme_serial="opertur-install",
                         memory=256, firmware=(OVMF / "OVMF_CODE.fd", variables),
                         stay_on_shutdown=False)

        with (logs / "install.log").open("wb") as log, guest(log, iso) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 300)

        if not close_only:
            with ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server:
                t = Thread(target=server.serve_forever, daemon=True)
                t.start()
                wrapper = work / "qemu-fixture"
                forwarding = f"guestfwd=tcp:10.0.2.100:8080-tcp:127.0.0.1:{server.server_port}"
                wrapper.write_text(
                    '#!/bin/sh\nexec qemu-system-x86_64 "$@" '
                    f'-netdev user,id=fixture,restrict=on,{forwarding} -device e1000,netdev=fixture\n'
                )
                wrapper.chmod(0o700)
                try:
                    # QEMU's TCP chardev is shared by guestfwd sockets. Reboot
                    # between requests so each probes a new chardev/host connection.
                    for i in range(1, 4):
                        with (logs / f"guest-{i}.log").open("wb") as log, guest(log, qemu=str(wrapper)) as g:
                            g.wait_for(b"[DHCP] Configuration complete", 45)
                            g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
                            g.wait_for(b"OS> ", 60)
                            g.send(b"run /service-net.elf\r")
                            out = g.wait_for(b"OS> ", 90)
                            if b"SERVICE-NET PASS" not in out:
                                raise RuntimeError(out[-1500:])
                            print(f"PASS HTTP fixture, cold boot {i}", flush=True)
                            g.send(b"poweroff\r")
                            g.wait_for(b"System poweroff.", 30)
                            assert g.process.wait(timeout=20) == 0
                finally:
                    server.shutdown()
                    t.join()

        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        wrapper = work / "qemu-close-fixture"
        wrapper.write_text(
            '#!/bin/sh\nexec qemu-system-x86_64 "$@" '
            f'-netdev user,id=close,restrict=on,hostfwd=tcp:127.0.0.1:{port}-10.0.2.15:18081 '
            f'-device e1000,netdev=close -object filter-dump,id=packetlog,netdev=close,file={logs}/close.pcap\n'
        )
        wrapper.chmod(0o700)
        with (logs / "tcp-close.log").open("wb") as log, guest(log, qemu=str(wrapper)) as g:
            g.wait_for(b"[DHCP] Configuration complete", 45)
            g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
            g.wait_for(b"OS> ", 60)
            g.send(b"run /tcp-close.elf\r")
            g.wait_for(b"TCP-CLOSE READY", 30)
            for i in range(24):
                with socket.create_connection(("127.0.0.1", port), timeout=15) as peer:
                    peer.sendall(bytes((i,)))
                    assert peer.recv(1) == bytes((i,)), i
                    peer.shutdown(socket.SHUT_WR)
                    assert peer.recv(1) == b"", i
                g.wait_for(f"TCP-CLOSE ROUND {i}\r\n".encode(), 10)
            g.wait_for(b"TCP-CLOSE PASS", 10)
            g.wait_for(b"OS> ", 10)
            g.send(b"poweroff\r")
            g.wait_for(b"System poweroff.", 30)
            assert g.process.wait(timeout=20) == 0
        print("PASS 24 graceful TCP shutdowns with slot reuse on one boot", flush=True)


if __name__ == "__main__":
    p = ArgumentParser(description=__doc__)
    p.add_argument("--iso", required=True, type=Path)
    p.add_argument("--logs", required=True, type=Path)
    p.add_argument("--close-only", action="store_true")
    a = p.parse_args()
    run(a.iso.resolve(), a.logs.resolve(), a.close_only)
