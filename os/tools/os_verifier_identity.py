"""Stamp the exact updater included in the signed kernel, or disable it."""
import hashlib
import json
import os
from pathlib import Path
import re
import sys

target = Path(sys.argv[1]).resolve()
image = target.with_suffix(".bin")
path = os.environ.get("OPERTUR_OS_VERIFIER_ELF", "")
digest = os.environ.get("OPERTUR_OS_VERIFIER_HASH", "")
data = b""
if path:
    with Path(path).open("rb") as stream:
        data = stream.read(1024 * 1024 + 1)
    if not (64 <= len(data) <= 1024 * 1024 and data.startswith(b"\x7fELF\x02\x01")):
        raise SystemExit("invalid OS verifier ELF")
    if not re.fullmatch(r"[a-f0-9]{64}", digest) or hashlib.sha256(data).hexdigest() != digest:
        raise SystemExit("OS verifier ELF does not match its build SHA-256")
elif digest:
    raise SystemExit("an OS verifier digest requires the corresponding ELF")

header = "#define OPERTUR_OS_VERIFIER_ENABLED %d\n" % int(bool(data))
if data:
    header += "#define OPERTUR_OS_VERIFIER_IMAGE %s\n" % json.dumps(str(image), ensure_ascii=False)
    header += "/* SHA-256: %s */\n" % digest
    if not image.exists() or image.read_bytes() != data:
        image.write_bytes(data)
if not target.exists() or target.read_text() != header:
    target.write_text(header)
