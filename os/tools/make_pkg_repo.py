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


def read_package(path):
    with path.open("rb") as stream:
        data = stream.read(128 * 1024 + 1)
    if not data or len(data) > 128 * 1024 or len(data) % 512:
        raise ValueError(f"{path}: package does not fit the bounded USTAR profile")
    with tarfile.open(fileobj=BytesIO(data), mode="r:") as tar:
        meta = tar.next()
        if not meta or meta.name != "metadata.ini" or not meta.isfile() or meta.size > 1024:
            raise ValueError(f"{path}: missing package metadata")
        match = META.fullmatch(tar.extractfile(meta).read())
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
