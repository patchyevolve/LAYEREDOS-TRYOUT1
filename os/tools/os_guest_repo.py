#!/usr/bin/env python3
"""Build and serve an isolated OPERtur OS update repository for QEMU."""
import argparse
from hashlib import sha256
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import ssl
import struct
import subprocess
import time

HOST = "opertur-os.test"
ADDRESS = "10.0.2.100"
PORT = 8443
DOMAIN = b"OPERtur-OS-MANIFEST-v1\n"
PIECE = 64 * 1024


def openssl(*args, **kwargs):
    return subprocess.check_output(["openssl", *args], stderr=subprocess.DEVNULL, **kwargs)


def profile(root):
    root.mkdir(mode=0o700)
    ca, ca_key, csr, server, server_key, publisher = [
        root / name for name in ("ca.pem", "ca.key", "server.csr", "server.pem",
                                 "server.key", "publisher.key")]
    openssl("req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes", "-sha256",
            "-days", "90", "-subj", "/CN=OPERtur isolated OS update CA",
            "-addext", "basicConstraints=critical,CA:TRUE",
            "-addext", "keyUsage=critical,keyCertSign", "-keyout", ca_key, "-out", ca)
    openssl("req", "-new", "-newkey", "rsa:2048", "-nodes", "-sha256",
            "-subj", f"/CN={HOST}", "-keyout", server_key, "-out", csr)
    ext = root / "tls.ext"
    ext.write_text(f"subjectAltName=DNS:{HOST}\nextendedKeyUsage=serverAuth\n")
    openssl("x509", "-req", "-in", csr, "-CA", ca, "-CAkey", ca_key, "-CAcreateserial",
            "-days", "89", "-sha256", "-extfile", ext, "-out", server)
    openssl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:3072", "-out", publisher)
    ca_der = openssl("x509", "-in", ca, "-outform", "DER")
    key_der = openssl("rsa", "-in", publisher, "-RSAPublicKey_out", "-outform", "DER")
    (root / "os-update-ca.der").write_bytes(ca_der)
    (root / "os-update-key.der").write_bytes(key_der)
    config = (
        f"OPERTUR-REPO-1\nhost={HOST}\nport={PORT}\npeer={ADDRESS}\nca=/os-update-ca.der\n"
        f"ca-sha256={sha256(ca_der).hexdigest()}\nkey=os-publisher\n"
        f"key-sha256={sha256(key_der).hexdigest()}\nfloor=6\n"
    ).encode()
    (root / "os-update.conf").write_bytes(config)
    (root / "CONFIG_SHA256").write_text(sha256(config).hexdigest() + "\n")


def manifest(profile_dir, image, seq, expires):
    if not 512 <= len(image) <= 4 * 1024**2 or image[:2] != b"MZ" or not 0 < seq < 2**64 - 1:
        raise ValueError("invalid image or release number")
    body = struct.pack("<8sQQQ32s", b"OPOSX641", seq, expires, len(image), sha256(image).digest())
    signature = openssl("dgst", "-sha256", "-sign", profile_dir / "publisher.key",
                        "-sigopt", "rsa_padding_mode:pss", "-sigopt", "rsa_mgf1_md:sha256",
                        "-sigopt", "rsa_pss_saltlen:digest", input=DOMAIN + body)
    return body, signature


def publish(profile_dir, target, image_path, release, lifetime_days):
    target.mkdir(mode=0o700)
    image = image_path.read_bytes()
    body, signature = manifest(profile_dir, image, release, int(time.time()) + lifetime_days * 86400)
    (target / f"os-{release}.efi").write_bytes(image)
    for off in range(0, len(image), PIECE):
        (target / f"os-{release}-{off // PIECE:03}.part").write_bytes(image[off:off+PIECE])
    (target / "os-current.manifest").write_bytes(body)
    (target / "os-current.sig").write_bytes(signature)


def write_body(stream, body):
    # Pace the localhost demo to the emulated guest NIC, rather than
    # writing a whole piece as a loopback-sized burst.
    for offset in range(0, len(body), 4096):
        stream.write(body[offset:offset+4096])
        if offset + 4096 < len(body):
            time.sleep(0.012)


class FixtureHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        if not re.fullmatch(r"/repo/(os-current\.(manifest|sig)|os-[1-9][0-9]{0,19}-[0-9]{3}\.part|index(\.sig)?|tree-1\.0\.(pkg|sig))", self.path):
            self.send_error(404)
            return
        name = self.path.split("/")[-1]
        try:
            body = (self.server.repo / name).read_bytes()
        except FileNotFoundError:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.server.paced:
            write_body(self.wfile, body)
        else:
            self.wfile.write(body)


class TLSRepo(ThreadingHTTPServer):
    daemon_threads = True
    def __init__(self, repo, cert, key, port=0, handler=FixtureHandler, paced=False):
        self.repo = repo
        self.paced = paced
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.minimum_version = ssl.TLSVersion.TLSv1_3
        self.context.load_cert_chain(cert, key)
        super().__init__(("127.0.0.1", port), handler)

    def get_request(self):
        sock, peer = super().get_request()
        sock.settimeout(12)
        try:
            return self.context.wrap_socket(sock, server_side=True), peer
        except OSError:
            sock.close()
            raise


def main():
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="command", required=True)
    a = sub.add_parser("profile")
    a.add_argument("directory", type=Path)
    a = sub.add_parser("publish")
    a.add_argument("profile", type=Path)
    a.add_argument("repository", type=Path)
    a.add_argument("signed_efi", type=Path)
    a.add_argument("release", type=int)
    a.add_argument("--lifetime-days", type=int, default=30, choices=range(1, 61))
    a = sub.add_parser("serve")
    a.add_argument("repo", type=Path)
    a.add_argument("cert", type=Path)
    a.add_argument("key", type=Path)
    a.add_argument("--port", type=int, default=18443)
    a.add_argument("--pace", action="store_true", help="optional compatibility pacing for older guests")
    args = p.parse_args()
    os.umask(0o077)
    if args.command == "profile":
        profile(args.directory)
    elif args.command == "publish":
        publish(args.profile, args.repository, args.signed_efi, args.release, args.lifetime_days)
    else:
        with TLSRepo(args.repo, args.cert, args.key, args.port, paced=args.pace) as server:
            print(f"OPERtur HTTPS repository on 127.0.0.1:{server.server_port}", flush=True)
            server.serve_forever()


if __name__ == "__main__":
    main()
