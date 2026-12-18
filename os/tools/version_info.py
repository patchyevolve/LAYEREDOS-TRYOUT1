"""Read the same version constant compiled into the kernel."""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parent.parent
HEADER = ROOT / "src/include/opertur_version.h"


def version():
    match = re.search(r'^#define OPERTUR_VERSION "([^"]+)"$', HEADER.read_text(), re.M)
    if not match or not re.fullmatch(r"(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}(?:-rc\.[1-9][0-9]*)?", match[1]):
        raise ValueError("expected OPERTUR_VERSION in major.minor.patch[-rc.N] format")
    return match[1]
