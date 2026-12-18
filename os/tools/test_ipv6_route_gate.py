"""Prove SLAAC, next-hop choice and exact routed UDP on an isolated QEMU link."""
import ipaddress
import shutil
import socket
import tempfile
from threading import Thread
from pathlib import Path
import struct
import sys

import test_dns_gate as gate

def addr(s):
    return ipaddress.IPv6Address(s).packed

ROUTER = addr("fe80::1")
PREFIX = addr("2001:db8:1::")
REMOTE = addr("2001:db8:2::99")
ROUTER_MAC = bytes.fromhex("525400ab1234")
ALL_NODES = addr("ff02::1")
ALL_NODES_MAC = bytes.fromhex("333300000001")
PAYLOAD = b"ipv6-routed-udp\0"
TCP_PAYLOAD = b"ipv6-routed-tcp\0"
ISN = 0x100a906d

def tcp_reply(mac, dst, sport, dport, seq, ack, flags, data=b""):
    tcp = struct.pack("!HHIIBBHHH", sport, dport, seq, ack,
                      0x50, flags, 8192, 0, 0) + data
    return make(mac, REMOTE, dst, 6, tcp, 64)

def pseudo(src, dst, proto, payload):
    return src + dst + struct.pack("!I3xB", len(payload), proto) + payload

def make(mac, src, dst, proto, body, hop):
    sumoff = {58: 2, 17: 6, 6: 16}[proto]
    check = gate.checksum(pseudo(src, dst, proto, body)) or 0xffff
    body = body[:sumoff] + struct.pack("!H", check) + body[sumoff + 2:]
    return (mac + ROUTER_MAC + b"\x86\xdd" +
            struct.pack("!IHBB16s16s", 0x60000000, len(body), proto, hop, src, dst) + body)

def response(frame):
    if len(frame) < 62 or frame[12:14] != b"\x86\xdd":
        return None
    _, length, proto, hop, src, dst = struct.unpack_from("!IHBB16s16s", frame, 14)
    if len(frame) < 54 + length:
        return None
    body = frame[54:54 + length]
    client_mac = frame[6:12]
    if proto == 58 and body[0] == 133:
        assert hop == 255 and gate.checksum(pseudo(src, dst, proto, body)) == 0
        adv = struct.pack("!BBHBBHII", 134, 0, 0, 64, 0, 1800, 0, 0)
        adv += bytes((1, 1)) + ROUTER_MAC
        adv += struct.pack("!4BIII16s", 3, 4, 64, 0xc0, 3600, 1800, 0, PREFIX)
        dest = ALL_NODES if src == bytes(16) else src
        return make(ALL_NODES_MAC if dest == ALL_NODES else client_mac, ROUTER, dest, 58, adv, 255)
    if proto == 58 and body[0] == 135 and body[8:24] == ROUTER and src != bytes(16):
        assert hop == 255 and gate.checksum(pseudo(src, dst, proto, body)) == 0
        na = struct.pack("!BBHI16s", 136, 0, 0, 0xe0000000, ROUTER) + bytes((2, 1)) + ROUTER_MAC
        return make(client_mac, ROUTER, src, 58, na, 255)
    if proto == 6 and dst == REMOTE and len(body) >= 20:
        sport, dport, seq, ack, offset, flags, _, _, _ = struct.unpack_from("!HHIIBBHHH", body)
        assert frame[:6] == ROUTER_MAC and src[:8] == PREFIX[:8]
        assert dport == 17280 and gate.checksum(pseudo(src, dst, proto, body)) == 0
        tcp_data = body[(offset >> 4) * 4:]
        if flags & 2:
            assert not tcp_data
            return tcp_reply(client_mac, src, dport, sport, ISN, (seq + 1) & 0xffffffff, 0x12)
        if tcp_data:
            assert ack == ISN + 1 and tcp_data == TCP_PAYLOAD
            print("IPv6 routed TCP observed with expected source, next hop and checksum", flush=True)
            return tcp_reply(client_mac, src, dport, sport, ISN + 1,
                             (seq + len(tcp_data)) & 0xffffffff, 0x18, tcp_data)
        if flags & 1:
            return tcp_reply(client_mac, src, dport, sport, ISN + 1 + len(TCP_PAYLOAD),
                             (seq + 1) & 0xffffffff, 0x11)
        return None
    if proto != 17 or dst != REMOTE:
        return None
    sport, dport, udp_len, check = struct.unpack_from("!HHHH", body)
    assert frame[:6] == ROUTER_MAC, "off-link destination must use the router's MAC"
    assert src[:8] == PREFIX[:8], "routed UDP must use the learned source prefix"
    assert dport == 17280 and udp_len == len(body) and body[8:] == PAYLOAD
    assert check and gate.checksum(pseudo(src, dst, proto, body)) == 0
    print("IPv6 routed UDP observed with expected source, next hop and checksum", flush=True)
    echo = struct.pack("!4H", dport, sport, udp_len, 0) + PAYLOAD
    return make(client_mac, REMOTE, src, 17, echo, 64)

def serve(listener, errors):
    try:
        conn, _ = listener.accept()
        with conn:
            while header := gate.read_exact(conn, 4):
                size = struct.unpack("!I", header)[0]
                if size > 65536:
                    return
                frame = gate.read_exact(conn, size)
                if frame is None:
                    return
                answer = response(frame)
                if answer:
                    conn.sendall(struct.pack("!I", len(answer)) + answer)
    except Exception as exc:
        errors.append(exc)


def test(iso, logs):
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opertur-ipv6-gate-") as t:
        work = Path(t)
        disk, nvram, wrapper = (work / name for name in ("disk.raw", "vars.fd", "qemu-ipv6"))
        with disk.open("wb") as f:
            f.truncate(48 * 1024 ** 2)
        def guest(log, media=None, exe="qemu-system-x86_64"):
            shutil.copyfile(gate.OVMF / "OVMF_VARS.fd", nvram)
            return gate.Guest(log, exe, disk, media, nvme=True, nvme_serial="opertur-install",
                              memory=256, firmware=(gate.OVMF / "OVMF_CODE.fd", nvram),
                              stay_on_shutdown=False)
        with (logs / "install.log").open("wb") as log, guest(log, iso) as vm:
            vm.wait_for(b"The highlighted entry", 90)
            vm.send(b"n")
            vm.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            vm.send(b"INSTALL UEFI nvme0\r")
            vm.wait_for(b"Installation complete. Power off, remove the ISO", 180)
        for i in (1, 2):
            with socket.create_server(("127.0.0.1", 0)) as server:
                port = server.getsockname()[1]
                wrapper.write_text(f'#!/bin/sh\nexec qemu-system-x86_64 "$@" -netdev socket,id=net,connect=127.0.0.1:{port} -device e1000,netdev=net\n')
                wrapper.chmod(0o700)
                errors = []
                worker = Thread(target=serve, args=(server, errors), daemon=True)
                worker.start()
                with (logs / f"guest-{i}.log").open("wb") as log, guest(log, exe=str(wrapper)) as vm:
                    vm.wait_for(b"[SLAAC] Configuration complete", 120)
                    vm.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
                    vm.wait_for(b"OS> ", 90)
                    vm.shell("run /ipv6-route-fixture.elf", b"IPV6-ROUTE PASS")
                    vm.send(b"poweroff\r")
                    vm.wait_for(b"System poweroff.", 30)
                    assert vm.process.wait(timeout=20) == 0
                worker.join(5)
                if errors:
                    raise errors[0]
            print(f"PASS SLAAC and routed IPv6 TCP/UDP, cold boot {i}", flush=True)


if __name__ == "__main__":
    test(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
