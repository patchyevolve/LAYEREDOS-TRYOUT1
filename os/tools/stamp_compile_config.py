#!/usr/bin/env python3
"""Record compile and link inputs without changing mtime for identical builds."""
import os
from pathlib import Path
import sys
from tempfile import NamedTemporaryFile

path=Path(sys.argv[1])
value=(os.environ["OPERTUR_COMPILE_CONFIG"]+"\n").encode()
if not path.exists() or path.read_bytes()!=value:
    with NamedTemporaryFile(dir=path.parent,prefix=path.name+".",delete=False) as f:
        f.write(value)
    tmp=Path(f.name)
    try:
        tmp.replace(path)
    finally:
        tmp.unlink(missing_ok=True)
