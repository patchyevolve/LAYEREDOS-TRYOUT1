#!/usr/bin/env python3
"""Create a signed offline staging directory for one OPERtur HTTPS repository."""
import argparse
from hashlib import sha256
from io import BytesIO
import os
from pathlib import Path
import re
import subprocess
import tarfile
import tempfile
import time

PACKAGE_DOMAIN = b"OPERtur-PKG-SIGN-v1\n"
INDEX_DOMAIN = b"OPERtur-INDEX-SIGN-v1\n"
META = re.compile(rb"\[package\]\nname=([a-z0-9][a-z0-9-]{0,31})\n"
                  rb"version=([a-z0-9][a-z0-9.-]{0,23})\n"
                  rb"(?:(?:format=(?:bundle|command)\n)|(?:format=(?:app|library)\n"
                  rb"(?:require=[a-z0-9][a-z0-9-]{0,31}\nversion=[a-z0-9][a-z0-9.-]{0,23}\n){0,4}))?")


SYS_META = re.compile(
    rb"\[package\]\nname=([a-z0-9][a-z0-9-]{0,31})\n"
    rb"version=([a-z0-9][a-z0-9.-]{0,23})\nformat=system\n\[files\]\n")
SYS_PART = re.compile(rb"[a-z0-9](?:[a-z0-9._-]*[a-z0-9_-])?")

def system_plan(raw):
    match = SYS_META.match(raw)
    if not match or not raw.endswith(b"\n"):
        raise ValueError("invalid system package header")
    if not re.fullmatch(rb"(?:0|[1-9][0-9]{0,5})(?:\.(?:0|[1-9][0-9]{0,5})){0,3}", match[2]):
        raise ValueError("system package version must be numeric")
    rows = raw[match.end():-1].split(b"\n")
    if not 1 <= len(rows) <= 8:
        raise ValueError("expected 1–8 system file assignments")
    names = set()
    targets = set()
    for row in rows:
        name, delim, dest = row.partition(b"=")
        parts = dest.split(b"/")
        if (not delim or not 1 <= len(name) <= 32 or not SYS_PART.fullmatch(name)
                or name in names or len(dest) >= 160 or not 4 <= len(parts) <= 8
                or parts[:2] != [b"", b"usr"] or parts[2] not in (b"bin", b"lib", b"share")
                or any(not 1 <= len(x) <= 56 or not SYS_PART.fullmatch(x) for x in parts[3:])):
            raise ValueError("invalid or duplicate system path assignment")
        if any(dest == prior or dest.startswith(prior+b"/") or prior.startswith(dest+b"/")
               for prior in targets):
            raise ValueError("conflicting system paths")
        names.add(name)
        targets.add(dest)
    return match, {b"data/"+name for name in names}


def read_package(path):
    with path.open("rb") as stream:
        data = stream.read(128 * 1024 + 1)
    if not data or len(data) > 128 * 1024 or len(data) % 512:
        raise ValueError(f"{path}: package does not fit the bounded USTAR profile")
    with tarfile.open(fileobj=BytesIO(data), mode="r:") as tar:
        meta = tar.next()
        if not meta or meta.name != "metadata.ini" or not meta.isfile() or meta.size > 2048:
            raise ValueError(f"{path}: missing package metadata")
        raw = tar.extractfile(meta).read()
        if SYS_META.match(raw):
            match, expected = system_plan(raw)
            members = set()
            while (entry := tar.next()) is not None:
                name = entry.name.encode("ascii")
                if (entry.type not in (tarfile.REGTYPE, tarfile.AREGTYPE) or entry.pax_headers
                        or entry.size <= 0 or name not in expected or name in members):
                    raise ValueError(f"{path}: invalid system package member {name!r}")
                members.add(name)
            if expected != members:
                raise ValueError(f"{path}: missing system package members")
        else:
            match = META.fullmatch(raw)
            if not match:
                raise ValueError(f"{path}: invalid package name or version")
    name, version = (value.decode("ascii") for value in match.groups())
    return name, version, data


def signature(key, domain, data):
    out = subprocess.check_output([
        "openssl", "dgst", "-sha256", "-sign", str(key), "-sigopt", "rsa_padding_mode:pss",
        "-sigopt", "rsa_mgf1_md:sha256", "-sigopt", "rsa_pss_saltlen:digest",
    ], input=domain + data)
    if len(out) != 384:
        raise ValueError("the repository requires an RSA-3072 signing key")
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--key", type=Path, required=True, help="publisher private RSA-3072 key")
    p.add_argument("--revision", type=int, required=True)
    p.add_argument("--expires", type=int, required=True, help="UTC Unix timestamp")
    p.add_argument("--out", type=Path, required=True, help="new staging directory")
    p.add_argument("packages", type=Path, nargs="+")
    a = p.parse_args()
    now = int(time.time())
    if not (0 < a.revision < 2**64 and now < a.expires <= now + 7*86400 and
            1 <= len(a.packages) <= 64 and not a.out.exists() and not a.out.is_symlink()):
        p.error("need a new output directory, revision >=1, 1–64 packages and expiry within seven days")
    try:
        packages = sorted(read_package(path) for path in a.packages)
        if len({name for name, _, _ in packages}) != len(packages):
            raise ValueError("only one version per package name is supported")
        with tempfile.TemporaryDirectory(prefix=".repo-stage-", dir=a.out.parent) as temporary:
            root = Path(temporary) / "staged"
            repo = root / "repo"
            repo.mkdir(parents=True)
            index = [f"OPERTUR-INDEX-1\nrevision={a.revision}\nexpires={a.expires}\n"]
            for name, version, data in packages:
                stem = name + "-" + version
                (repo / (stem + ".pkg")).write_bytes(data)
                (repo / (stem + ".sig")).write_bytes(signature(a.key, PACKAGE_DOMAIN, data))
                index.append(f"{name} {version} {len(data)} {sha256(data).hexdigest()}\n")
            blob = "".join(index).encode("ascii")
            if len(blob) > 16384:
                raise ValueError("index exceeds guest limit")
            (repo / "index").write_bytes(blob)
            (repo / "index.sig").write_bytes(signature(a.key, INDEX_DOMAIN, blob))
            if a.out.exists() or a.out.is_symlink():
                raise ValueError("output path already exists")
            os.rename(root, a.out)
    except (OSError, ValueError, tarfile.TarError, subprocess.CalledProcessError) as err:
        p.exit(1, f"package repo: {err}\n")
    print(f"Staged signed repository at {a.out}/repo (not served or published)")


if __name__ == "__main__":
    main()
