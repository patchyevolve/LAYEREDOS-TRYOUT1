#!/usr/bin/env python3
"""Provision a private OPERtur login database; never accept passwords on argv."""
import argparse
import getpass
import hashlib
import os
from pathlib import Path
import re
import secrets
import struct

MAGIC = b"OPLOGIN1"
ITERATIONS = 600_000
RECORD = struct.Struct("<32sII16s32s")
LIMIT = 8


def build_database(accounts):
    records = bytearray(MAGIC)
    names, ids = set(), set()
    for name, uid, gid, password in accounts:
        if not re.fullmatch(r"[a-z][a-z0-9_-]{0,30}", name):
            raise ValueError("invalid account name")
        if not 1000 <= uid < 2**31 or not 1000 <= gid < 2**31:
            raise ValueError("expected non-system UID and GID")
        if name in names or uid in ids or len(names) == LIMIT:
            raise ValueError("duplicate account or too many accounts")
        if not 15 <= len(password) <= 128 or not all(32 <= ch <= 126 for ch in password):
            raise ValueError("use a 15–128 character printable ASCII passphrase")
        names.add(name)
        ids.add(uid)
        salt = secrets.token_bytes(16)
        verifier = hashlib.pbkdf2_hmac("sha256", password, salt, ITERATIONS)
        records.extend(RECORD.pack(name.encode("ascii"), uid, gid, salt, verifier))
    if not names:
        raise ValueError("no accounts supplied")
    return bytes(records)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("out", type=Path)
    p.add_argument("--account", required=True, action="append", metavar="NAME:UID:GID")
    args = p.parse_args()
    if not os.isatty(0):
        p.error("use an interactive terminal")
    rows = []
    try:
        for spec in args.account:
            name, uid, gid = spec.split(":")
            if not re.fullmatch(r"[a-z][a-z0-9_-]{0,30}", name):
                raise ValueError("invalid account name")
            first = getpass.getpass(f"Passphrase for {name}: ")
            if first != getpass.getpass("Repeat passphrase: "):
                raise ValueError("passphrases differ")
            rows.append((name, int(uid), int(gid), first.encode("ascii")))
        data = build_database(rows)
        with os.fdopen(os.open(args.out, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as f:
            f.write(data)
    except (ValueError, OSError) as exc:
        p.error(str(exc))


if __name__ == "__main__":
    main()
