#!/usr/bin/env python3
"""End-to-end signed package trust gate on a new disposable UEFI NVMe disk."""
import argparse
from hashlib import sha256
from io import BytesIO
from pathlib import Path
import os
import shlex
import shutil
import subprocess
import tarfile
import tempfile

from mk_bios_iso import build
from mksfs import build_boot_sfs
from test_bios_iso import Guest

DOMAIN = b"OPERtur-PKG-SIGN-v1\n"
OVMF = Path("/usr/share/edk2/ovmf")


def ustar(name, files, *, bundle=False):
    meta = f"[package]\nname={name}\nversion=1.0\n".encode()
    if bundle:
        meta += b"format=bundle\n"
    out = BytesIO()
    with tarfile.open(fileobj=out, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for path, data in [("metadata.ini", meta), *files]:
            info = tarfile.TarInfo(path)
            info.size = len(data)
            tar.addfile(info, BytesIO(data))
    return out.getvalue()


def openssl(*args, **kwargs):
    return subprocess.check_output(["openssl", *map(str, args)], **kwargs)


def fixtures(out):
    base = ustar("demo", [("data/payload", b"SIGNED DEMO CONTENT\n")])
    alternate = ustar("demo", [("data/payload", b"SIGNED ALTERNATE\n")])
    bundle = ustar("set", [("data/config", b"SIGNED CONFIG\n"),
                         ("data/readme", b"SIGNED README\n")], bundle=True)
    malformed = ustar("bad", [("data/payload", b"not an accepted archive"), ("extra", b"x")])
    with tempfile.TemporaryDirectory(prefix="ephemeral-keys-", dir=out) as path:
        key, other, weak = (Path(path) / f"{name}.pem" for name in ("publisher", "other", "weak"))
        for path, bits in ((key, 3072), (other, 3072), (weak, 2048)):
            openssl("genpkey", "-algorithm", "RSA", "-pkeyopt", f"rsa_keygen_bits:{bits}",
                    "-out", path, stderr=subprocess.DEVNULL)

        def public(path):
            return openssl("rsa", "-in", path, "-RSAPublicKey_out", "-outform", "DER",
                           stderr=subprocess.DEVNULL)

        def sign(payload, signer=key, domain=DOMAIN, salt="digest"):
            return openssl("dgst", "-sha256", "-sign", signer,
                           "-sigopt", "rsa_padding_mode:pss", "-sigopt", f"rsa_pss_saltlen:{salt}",
                           "-sigopt", "rsa_mgf1_md:sha256", input=domain + payload)

        sig = sign(base)
        return {
            "demo.pkg": base, "demo.sig": sig, "alt.pkg": alternate, "alt.sig": sign(alternate),
            "set.pkg": bundle, "set.sig": sign(bundle),
            "bad.pkg": malformed, "bad.sig": sign(malformed),
            "other.sig": sign(base, other), "wrong-domain.sig": sign(base, domain=b""),
            "wrong-salt.sig": sign(base, salt="20"), "short.sig": sig[:-1], "long.sig": sig + b"\x00",
            "damaged.sig": sig[:-1] + bytes([sig[-1] ^ 1]),
            "publisher.der": public(key), "other.der": public(other), "weak.der": public(weak),
        }


def run(iso, out, cpus, digest, pins):
    disk = out / "disk.raw"
    with disk.open("xb") as stream:
        stream.truncate(128 * 1024**2)
    variables = out / "vars.fd"
    launcher = out / "qemu"
    exe = shlex.quote(os.getenv("QEMU", "qemu-system-x86_64"))
    launcher.write_text(f'#!/bin/sh\nexec {exe} "$@" -smp {cpus} -cpu qemu64,+rdrand\n')
    launcher.chmod(0o700)

    def vm(log, media=None):
        shutil.copyfile(OVMF / "OVMF_VARS.fd", variables)
        return Guest(log, str(launcher), disk, media, nvme=True, nvme_serial="opertur-install",
                     firmware=(OVMF / "OVMF_CODE.fd", variables),
                     memory=1024 if cpus == 16 else 512, stay_on_shutdown=False,
                     accel="tcg,thread=multi")

    def cmd(g, line, expected):
        g.send(line.encode() + b"\r")
        output = g.wait_for(b"OS> ", 90)
        assert expected in output, (line, output[-2500:])
        return output

    def signed(g, verb, archive, sig, publisher, expected, *, pin=None):
        if pin is None:
            pin = pins.get(publisher, pins["publisher"])
        return cmd(g, f"run /pkg.elf {verb}-signed /{archive} /{sig} {publisher} {pin}", expected)

    def empty_packages(g):
        out = cmd(g, "ls -a /packages", b"  ..  (directory)")
        assert out.split(b"\r\n")[1:3] == [b"  .  (directory)", b"  ..  (directory)"], out
        entries = [line for line in out.split(b"\r\n")[3:] if line.strip()]
        assert not entries, out

    def stop(g):
        g.send(b"poweroff\r")
        assert b"[POWER] Block cache synced" in g.wait_for(b"System poweroff.", 90)
        assert g.process.wait(timeout=25) == 0

    with (out / "install.log").open("wb") as log, vm(log, iso) as g:
        g.wait_for(b"The highlighted entry", 90)
        g.send(b"n")
        g.wait_for(b"Type exactly INSTALL UEFI nvme0", 150)
        g.send(b"INSTALL UEFI nvme0\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO", 360)
    for boot in (1, 2):
        with (out / f"boot-{boot}.log").open("wb") as log, vm(log) as g:
            startup = g.wait_for(b"[SFS] Mounted on 'nvme0p2'", 200)
            if cpus == 16:
                assert b"[SMP] 15/15 AP(s) online" in startup
            # Synchronize to a command result even if a boot log divides the prompt.
            g.wait_for(b"Try version or help.", 90)
            g.send(b"echo PACKAGE_GATE_READY\r")
            g.wait_for(b"\r\nPACKAGE_GATE_READY\r\n", 45)
            g.wait_for(b"OS> ", 35)
            if boot == 1:
                cmd(g, "mkdir /packages", b"mkdir /packages")
                signed(g, "install", "demo.pkg", "demo.sig", "publisher", b"unsafe publisher trust directory")
                cmd(g, "mkdir /pkg-keys", b"mkdir /pkg-keys")
                cmd(g, "cp /publisher.der /pkg-keys/publisher.der", b"cp:")
                cmd(g, "cp /other.der /pkg-keys/other.der", b"cp:")
                cmd(g, "cp /weak.der /pkg-keys/weak.der", b"cp:")
                cmd(g, "ln -s /publisher.der /pkg-keys/link.der", b"ln:")
                cmd(g, "chmod 0666 /pkg-keys/publisher.der", b"chmod: /pkg-keys/publisher.der ->")
                signed(g, "install", "demo.pkg", "demo.sig", "publisher", b"unknown or unsafe publisher key")
                cmd(g, "chmod 0644 /pkg-keys/publisher.der", b"chmod: /pkg-keys/publisher.der ->")
                cmd(g, "chmod 0777 /pkg-keys", b"chmod: /pkg-keys ->")
                signed(g, "install", "demo.pkg", "demo.sig", "publisher", b"unsafe publisher trust directory")
                cmd(g, "chmod 0755 /pkg-keys", b"chmod: /pkg-keys ->")
                cmd(g, "ls /pkg-keys", b"publisher.der")
                signed(g, "install", "demo.pkg", "demo.sig", "publisher",
                       b"publisher key fingerprint mismatch", pin=pins["other"])
                signed(g, "install", "demo.pkg", "demo.sig", "publisher",
                       b"invalid publisher key fingerprint", pin="z" * 64)
                for archive, sig, key, reject in (
                    ("demo.pkg", "demo.sig", "missing", b"unknown or unsafe publisher key"),
                    ("demo.pkg", "demo.sig", "link", b"unknown or unsafe publisher key"),
                    ("demo.pkg", "demo.sig", "../publisher", b"unsafe publisher trust directory or key ID"),
                    ("demo.pkg", "demo.sig", "other", b"publisher signature rejected"),
                    ("demo.pkg", "demo.sig", "weak", b"publisher signature rejected"),
                    ("demo.pkg", "other.sig", "publisher", b"publisher signature rejected"),
                    ("alt.pkg", "demo.sig", "publisher", b"publisher signature rejected"),
                    ("demo.pkg", "damaged.sig", "publisher", b"publisher signature rejected"),
                    ("demo.pkg", "wrong-domain.sig", "publisher", b"publisher signature rejected"),
                    ("demo.pkg", "wrong-salt.sig", "publisher", b"publisher signature rejected"),
                    ("demo.pkg", "missing.sig", "publisher", b"signature missing or wrong length"),
                    ("demo.pkg", "short.sig", "publisher", b"signature missing or wrong length"),
                    ("demo.pkg", "long.sig", "publisher", b"signature missing or wrong length"),
                    ("bad.pkg", "bad.sig", "publisher", b"unsupported or invalid archive"),
                ):
                    signed(g, "install", archive, sig, key, reject)
                signed(g, "recover", "demo.pkg", "other.sig", "publisher", b"publisher signature rejected")
                signed(g, "verify", "demo.pkg", "demo.sig", "publisher", b"PKG: verified demo 1.0")
                cmd(g, f"run /pkg.elf verify /demo.pkg {digest}", b"PKG: verified demo 1.0")
                empty_packages(g)
                print("PASS rejected package/signature/trust cases left no package or staging files", flush=True)
                signed(g, "install", "demo.pkg", "demo.sig", "publisher", b"PKG: installed demo 1.0")
                signed(g, "install", "alt.pkg", "alt.sig", "publisher", b"PKG: not installed")
                cmd(g, "cat /packages/demo", b"SIGNED DEMO CONTENT")
                signed(g, "install", "set.pkg", "set.sig", "publisher", b"PKG: installed bundle set 1.0")
                cmd(g, "run /pkg.elf read set config", b"SIGNED CONFIG")
                # Leave an interrupted, fully staged bundle for signed recovery.
                cmd(g, "ln /packages/set /packages/.set.bundle-stage", b"ln:")
                cmd(g, "rm /packages/set", b"rm")
                print("PASS signed individual package and bundle; valid signature cannot overwrite", flush=True)
            else:
                cmd(g, "cat /packages/demo", b"SIGNED DEMO CONTENT")
                cmd(g, "run /pkg.elf list", b"PKG: 1 verified package(s)")
                signed(g, "recover", "set.pkg", "bad.sig", "publisher", b"publisher signature rejected")
                cmd(g, "run /pkg.elf info set", b"no matching verified installation")
                signed(g, "recover", "set.pkg", "set.sig", "publisher", b"PKG: installed bundle set 1.0")
                cmd(g, "run /pkg.elf read set readme", b"SIGNED README")
                cmd(g, "run /pkg.elf list", b"PKG: 2 verified package(s)")
                cmd(g, "run /pkg.elf remove demo", b"PKG: removed demo")
                cmd(g, "run /pkg.elf remove set", b"PKG: removed")
                empty_packages(g)
                print("PASS cold boot persistence; signed recovery refused bad signature and restored trusted bundle", flush=True)
            stop(g)
    print(f"PASS signed package gate on installed UEFI NVMe at {cpus} vCPUs", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pkg", required=True, type=Path, help="maintained build pkg.elf")
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--cpus", choices=(1, 16), default=16, type=int)
    args = parser.parse_args()
    pkg, out = args.pkg.resolve(), args.out.resolve()
    out.mkdir()
    os.chdir(Path(__file__).resolve().parent.parent)
    files = fixtures(out)
    files["pkg.elf"] = pkg.read_bytes()
    digest = sha256(files["demo.pkg"]).hexdigest()
    pins = {name: sha256(files[name + ".der"]).hexdigest()
            for name in ("publisher", "other", "weak")}
    k = Path("build").resolve()
    build_boot_sfs(k, out / "fixture.sfs", files, total_blocks=8192)
    build(k / "kernel.elf", out / "fixture.sfs", out / "fixture.iso",
          Path("boot/grub.cfg").resolve(), uefi_kernel=k / "kernel-uefi.elf")
    run(out / "fixture.iso", out, args.cpus, digest, pins)


if __name__ == "__main__":
    main()
