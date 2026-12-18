#!/usr/bin/env python3
"""Emit a stable kernel header identifying the source used for this build."""
import os
from pathlib import Path
import re
import subprocess
import sys


def source_id():
    explicit = os.environ.get("OPERTUR_SOURCE_REV", "")
    if explicit:
        if not re.fullmatch(r"[0-9a-f]{40}(?:-dirty)?", explicit):
            raise ValueError("SOURCE_REV must be a full Git SHA, optionally followed by -dirty")
        return explicit
    def git(*args):
        return subprocess.check_output(["git", *args], stderr=subprocess.DEVNULL, text=True).strip()
    try:
        if Path(git("rev-parse", "--show-toplevel")) != Path.cwd().parent:
            return "unknown"
        rev = git("rev-parse", "HEAD")
        return rev + ("-dirty" if git("status", "--porcelain", "--untracked-files=no") else "")
    except subprocess.CalledProcessError:
        return "unknown"


out = Path(sys.argv[1])
value = f'#define OPERTUR_SOURCE_REV "{source_id()}"\n'
if not out.exists() or out.read_text() != value:
    tmp = out.with_suffix(".tmp")
    tmp.write_text(value)
    tmp.replace(out)
