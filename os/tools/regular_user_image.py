"""Build-time account metadata for an opt-in, privately signed installed image."""

import os
from pathlib import Path
import re
import stat

from mk_login_db import LIMIT, MAGIC, RECORD
from mksfs import SFS_MAGIC_OWNERS


def provision(database: Path, login_binary: Path):
    # Read at most the supported number of bounded records. The database is
    # sensitive even though it contains verifiers, not plaintext passphrases.
    with os.fdopen(os.open(database, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), "rb") as stream:
        st = os.fstat(stream.fileno())
        if not stat.S_ISREG(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077:
            raise ValueError("the login database must be a private owner-only regular file")
        raw = stream.read(len(MAGIC) + LIMIT * RECORD.size + 1)
    count, remainder = divmod(len(raw) - len(MAGIC), RECORD.size)
    if not raw.startswith(MAGIC) or remainder or not 1 <= count <= LIMIT:
        raise ValueError("invalid login database header or size")
    dirs, ids = {}, set()
    for name, uid, gid, _, _ in RECORD.iter_unpack(raw[len(MAGIC):]):
        decoded = name.rstrip(b"\0")
        if not re.fullmatch(rb"[a-z][a-z0-9_-]{0,30}", decoded):
            raise ValueError("invalid account name")
        home = "home/" + decoded.decode("ascii")
        if home in dirs or uid in ids or not (1000 <= uid < 2**31 and 1000 <= gid < 2**31):
            raise ValueError("duplicate or invalid non-admin account")
        dirs[home] = (uid, gid, 0o700)
        ids.add(uid)
    with login_binary.open("rb") as stream:
        login = stream.read(1048577)
    if not login.startswith(b"\x7fELF") or len(login) > 1048576:
        raise ValueError("missing or oversized login console")
    files = {"init.login": b"required\n", "login-console.elf": login,
             "etc/opertu-login.db": raw}
    return files, {"format_magic": SFS_MAGIC_OWNERS, "directories": dirs,
                   "file_modes": {"etc/opertu-login.db": 0o600}}
