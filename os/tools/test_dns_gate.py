"""Run a local, isolated QEMU Ethernet DNS fixture, with no Internet route."""
from argparse import ArgumentParser
from pathlib import Path
from threading import Thread
import os
import shutil
import socket
import struct
import tempfile

from test_bios_iso import Guest

OVMF = Path("/usr/share/edk2/ovmf")
LEASE_TEST = os.environ.get("OPERTUR_DHCP_DNS_GATE") == "1"
CLIENT_IP = bytes((192, 0, 2, 14))
GATEWAY = bytes((192, 0, 2, 1))
RESOLVER = bytes((198, 51, 100, 53)) if LEASE_TEST else bytes((10, 0, 2, 53))
MAC = bytes.fromhex("525400ab1234")
ANSWER = bytes((192, 0, 2, 42))
QUESTION = b"\x07service\x04test\0\0\x01\0\x01"
RETRY = b"\x05retry\x04test\0\0\x01\0\x01"
MISSING = b"\x07missing\x04test\0\0\x01\0\x01"


def read_exact(sock, length):
    data = bytearray()
    while len(data) != length:
        b = sock.recv(length - len(data))
        if not b:
            return None
        data.extend(b)
    return bytes(data)


def checksum(packet):
    padded = packet + b"\0" if len(packet) % 2 else packet
    total = sum(struct.unpack(f"!{len(padded) // 2}H", padded))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return (~total) & 0xffff


def udp_reply(mac, source, dest, sport, dport, payload):
    udp = struct.pack("!4H", sport, dport, len(payload) + 8, 0) + payload
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, len(udp) + 20,
                     1, 0, 64, 17, 0, source, dest)
    ip = ip[:10] + struct.pack("!H", checksum(ip)) + ip[12:]
    return mac + MAC + b"\x08\0" + ip + udp


def dhcp_reply(frame, ip, q):
    # Respond to the guest's ordinary discover/select transaction only.
    if len(q) < 244 or q[0:3] != b"\x01\x01\x06" or q[236:240] != b"\x63\x82\x53\x63":
        return None
    assert q[12:16] == bytes(4) and ip[12:16] == bytes(4), "DHCP selecting without a lease must use source zero"
    assert q[240:242] == b"\x35\x01"
    if q[242] not in (1, 3):
        return None
    if q[242] == 3:
        assert b"\x32\x04" + CLIENT_IP in q[243:] and b"\x36\x04" + GATEWAY in q[243:]
    kind = 2 if q[242] == 1 else 5
    bootp = bytearray(240)
    bootp[:3] = b"\x02\x01\x06"
    bootp[4:8] = q[4:8]
    bootp[16:20] = CLIENT_IP
    bootp[28:34] = frame[6:12]
    bootp[236:240] = q[236:240]
    options = (bytes((53, 1, kind, 54, 4)) + GATEWAY +
               bytes((1, 4, 255, 255, 255, 224, 3, 4)) + GATEWAY +
               bytes((6, 4)) + RESOLVER + bytes((51, 4, 0, 0, 14, 16, 255)))
    return udp_reply(b"\xff" * 6, GATEWAY, b"\xff" * 4, 67, 68, bootp + options)


TCP_NAME = b"\x03tcp\x04test\0\0\x01\0\x01"
TCP_ISN = 0x124ab380

def tcp_dns_response(frame, ip):
    if len(ip) < 40 or ip[16:20] != RESOLVER:
        return None
    segment = ip[20:struct.unpack_from("!H", ip, 2)[0]]
    sport, dport, seq, ack, off, flags, _, _, _ = struct.unpack_from("!HHIIBBHHH", segment)
    if dport != 53: return None
    client = ip[12:16]
    mac = frame[6:12]
    def reply(s, a, f, data=b""):
        tcp = struct.pack("!HHIIBBHHH", dport, sport, s, a, 0x50, f, 8192, 0, 0) + data
        v = checksum(RESOLVER + client + struct.pack("!BBH", 0, 6, len(tcp)) + tcp)
        tcp = tcp[:16] + struct.pack("!H", v) + tcp[18:]
        hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, len(tcp)+20, 1, 0, 64, 6, 0, RESOLVER, client)
        return mac + MAC + b"\x08\0" + hdr[:10] + struct.pack("!H", checksum(hdr)) + hdr[12:] + tcp
    if flags & 2:
        return reply(TCP_ISN, (seq + 1) & 0xffffffff, 0x12)
    data = segment[(off >> 4) * 4:]
    if data:
        query = data[2:]
        assert int.from_bytes(data[:2], "big") == len(query) and query[12:] == TCP_NAME
        answer = query[:2] + b"\x81\x80\0\x01\0\x01\0\0\0\0" + TCP_NAME
        answer += b"\xc0\x0c\0\x01\0\x01\0\0\0\x3c\0\x04" + ANSWER
        print("DNS TCP query observed after UDP truncation", flush=True)
        return reply(TCP_ISN + 1, (seq + len(data)) & 0xffffffff, 0x18, struct.pack("!H", len(answer)) + answer)
    if flags & 1:
        return reply(ack, (seq + 1) & 0xffffffff, 0x11)
    return None

def response(frame, dropped):
    if len(frame) >= 42 and frame[12:14] == b"\x08\x06":
        arp = frame[14:42]
        next_hop = GATEWAY if LEASE_TEST else RESOLVER
        if arp[:8] != b"\0\x01\x08\0\x06\x04\0\x01" or arp[24:28] != next_hop:
            return None
        return (arp[8:14] + MAC + b"\x08\x06" + arp[:6] + b"\0\x02" +
                MAC + next_hop + arp[8:18])
    if len(frame) < 54 or frame[12:14] != b"\x08\0":
        return None
    ip = frame[14:]
    if ip[0] != 0x45:
        return None
    if ip[9] == 6:
        return tcp_dns_response(frame, ip)
    if ip[9] != 17:
        return None
    src_port, dst_port, udp_len = struct.unpack("!HHH", ip[20:26])
    if udp_len < 8 or udp_len > len(ip) - 20:
        return None
    q = ip[28:20 + udp_len]
    if LEASE_TEST and dst_port == 67 and src_port == 68:
        return dhcp_reply(frame, ip, q)
    if dst_port != 53 or ip[16:20] != RESOLVER or len(q) < 12:
        return None
    if LEASE_TEST:
        assert frame[:6] == MAC and ip[12:16] == CLIENT_IP, "DNS must use leased address and gateway MAC"
    name = q[12:]
    if name == RETRY and not dropped:
        dropped.add(name)
        return None
    if name in (QUESTION, RETRY):
        payload = q[:2] + b"\x81\x80\0\x01\0\x01\0\0\0\0" + name
        payload += b"\xc0\x0c\0\x01\0\x01\0\0\0\x3c\0\x04" + ANSWER
    elif name[:-4].lower() == b"\x05alias\x04test\0" and name[-4:] in (b"\0\x01\0\x01", b"\0\x1c\0\x01"):
        # A appears first, followed by middle→final and alias→middle.
        # All three owners differ in case and reuse the question's .test.
        suffix = b"\xc0\x12"
        final = b"\x05FiNaL" + suffix
        middle = b"\x06MiDdLe" + suffix
        def rr(owner, kind, data):
            return owner + struct.pack("!HHIH", kind, 1, 60, len(data)) + data
        payload = q[:2] + b"\x81\x80\0\x01\0\x03\0\0\0\0" + name
        kind = name[-3]
        answer = ANSWER if kind == 1 else bytes.fromhex("20010db8000000000000000000000042")
        payload += rr(final, kind, answer)
        payload += rr(middle, 5, b"\x05final" + suffix)
        payload += rr(b"\xc0\x0c", 5, b"\x06middle" + suffix)
    elif name == b"\x06follow\x04test\0\0\x1c\0\x01":
        alias = b"\x08terminal\xc0\x13"
        payload = q[:2] + b"\x81\x80\0\x01\0\x01\0\0\0\0" + name
        payload += b"\xc0\x0c" + struct.pack("!HHIH", 5, 1, 60, len(alias)) + alias
    elif name == b"\x08terminal\x04test\0\0\x1c\0\x01":
        answer = bytes.fromhex("20010db8000000000000000000000042")
        payload = q[:2] + b"\x81\x80\0\x01\0\x01\0\0\0\0" + name
        payload += b"\xc0\x0c" + struct.pack("!HHIH", 28, 1, 60, len(answer)) + answer
    elif name == TCP_NAME:
        payload = q[:2] + b"\x83\x80\0\x01\0\0\0\0\0\0" + name
    elif name == MISSING:
        payload = q[:2] + b"\x81\x83\0\x01\0\0\0\0\0\0" + name
    else:
        return None
    return udp_reply(frame[6:12], RESOLVER, ip[12:16], 53, src_port, payload)



def serve(listener):
    conn, _ = listener.accept()
    with conn:
        dropped=set()
        while header := read_exact(conn, 4):
            length = struct.unpack("!I", header)[0]
            if length > 65536:
                return
            frame = read_exact(conn, length)
            if frame is None:
                return
            reply = response(frame,dropped)
            if reply:
                conn.sendall(struct.pack("!I", len(reply)) + reply)


def test(iso, logs):
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opertur-dns-test-") as t:
        work = Path(t)
        disk, nvram, wrapper = (work / x for x in ("disk.raw", "vars.fd", "qemu-dns"))
        with disk.open("wb") as f:
            f.truncate(48 * 1024 ** 2)
        def boot(log, media=None, exe="qemu-system-x86_64"):
            shutil.copyfile(OVMF / "OVMF_VARS.fd", nvram)
            return Guest(log, exe, disk, media, nvme=True, nvme_serial="opertur-install",
                         memory=256, firmware=(OVMF / "OVMF_CODE.fd", nvram),
                         stay_on_shutdown=False)
        with (logs / "install.log").open("wb") as log, boot(log, iso) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"n")
            g.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO", 300)
        for i in (1, 2):
            with socket.create_server(("127.0.0.1", 0)) as server:
                port = server.getsockname()[1]
                wrapper.write_text(f'#!/bin/sh\nexec qemu-system-x86_64 "$@" -netdev socket,id=dns,connect=127.0.0.1:{port} -device e1000,netdev=dns\n')
                wrapper.chmod(0o700)
                worker = Thread(target=serve, args=(server,), daemon=True)
                worker.start()
                with (logs / f"guest-{i}.log").open("wb") as log, boot(log, exe=str(wrapper)) as g:
                    if LEASE_TEST:
                        offer = g.wait_for(b"[DHCP] Configuration complete", 120)
                        assert b"Address set to 192.0.2.14/27" in offer, offer[-3500:]
                    g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 120)
                    g.wait_for(b"OS> ", 90)
                    g.send(b"run /dns-fixture.elf lease\r" if LEASE_TEST else b"run /dns-fixture.elf\r")
                    out = g.wait_for(b"OS> ", 35)
                    assert b"DNS-GATE PASS" in out, out[-3500:]
                    g.send(b"poweroff\r")
                    g.wait_for(b"System poweroff.", 30)
                    assert g.process.wait(timeout=20) == 0
                worker.join(5)
            print(f"PASS {'DHCP prefix, gateway and leased DNS' if LEASE_TEST else 'explicit DNS and no default without DHCP'}, cold boot {i}", flush=True)


if __name__ == "__main__":
    p = ArgumentParser(description=__doc__)
    p.add_argument("--iso", type=Path, required=True)
    p.add_argument("--logs", type=Path, required=True)
    a = p.parse_args()
    test(a.iso.resolve(), a.logs.resolve())
