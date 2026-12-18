#!/usr/bin/env python3
"""Check an exact packaged ISO: artifact identity, VM install and persistence."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import subprocess
import shutil
import tempfile

from test_bios_iso import Guest, checksum

MODES = ("bios", "uefi-ide", "uefi-nvme")
MARKER = b"RELEASE_CANDIDATE_CHECK"


def artifact(package):
    metadata = (package / "OPERTUR-RELEASE.json").read_bytes()
    manifest = json.loads(metadata)
    name = manifest["artifact"]
    if Path(name).name != name:
        raise ValueError("artifact name in manifest is not a local filename")
    iso = package / name
    # Do not run commands named in either manifest or checksum list.
    expected = (package / "SHA256SUMS").read_text().split()
    if len(expected) != 2 or expected[1] != name:
        raise ValueError("checksum list does not name the manifest artifact")
    with iso.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != expected[0]:
            raise ValueError("candidate checksum mismatch")
    with tempfile.TemporaryDirectory(prefix="opertur-manifest-check-") as directory:
        copy = Path(directory) / "manifest.json"
        subprocess.run(["xorriso", "-osirrox", "on", "-indev", iso, "-extract",
                        "/OPERTUR-RELEASE.json", copy], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if copy.read_bytes() != metadata:
            raise ValueError("embedded manifest does not match packaged manifest")
    return iso, f"OPERtur/TRY1 OS v{manifest['version']}".encode()


def check(args, work, iso, version, mode):
    directory = work / mode
    directory.mkdir()
    logs = args.logs / mode
    logs.mkdir()
    disk = directory / "disk.raw"
    uefi = mode != "bios"
    nvme = mode == "uefi-nvme"
    with disk.open("wb") as f:
        f.truncate((64 if uefi else 32) * 1024 * 1024)

    @contextmanager
    def vm(phase, media=None, stay_on_shutdown=True):
        variables = directory / "vars.fd"
        if uefi:
            shutil.copyfile(args.ovmf_vars, variables)
        with (logs / f"{phase}.log").open("wb") as log, Guest(
            log, args.qemu, disk, media, nvme=nvme, nvme_serial="opertur-install",
            machine="q35" if nvme else "pc", memory=256,
            firmware=(args.ovmf_code, variables) if uefi else None,
            stay_on_shutdown=stay_on_shutdown,
        ) as g:
            yield g

    if not nvme:
        before = checksum(disk)
        with vm("live", iso) as g:
            g.wait_for(b"The highlighted entry", 90)
            g.send(b"\r")
            g.wait_for(b"OS> ", 100)
            g.shell("version", version)
            g.shell("cat /version.txt", version)
        if checksum(disk) != before:
            raise RuntimeError(f"{mode}: live boot modified its target")

    with vm("install", iso) as g:
        g.wait_for(b"The highlighted entry", 90)
        g.send(b"n" if nvme else b"i")
        target = b"nvme0" if nvme else b"ata0"
        confirm = (b"INSTALL UEFI " if uefi else b"INSTALL ") + target
        g.wait_for(b"Type exactly " + confirm, 100)
        g.send(confirm + b"\r")
        g.wait_for(b"Installation complete.", 200)
    if uefi:
        subprocess.run(["sfdisk", "--verify", disk], check=True, stdout=subprocess.DEVNULL)
    with vm("installed", stay_on_shutdown=False) as g:
        g.wait_for(b"OS> ", 110)
        g.shell("version", version)
        g.shell("cat /version.txt", version)
        g.shell("run /hello-c.elf", b"=== ALL TESTS PASSED ===")
        g.shell("writefile /release-persist " + MARKER.decode(), b"writefile: ok")
        g.send(b"poweroff\r")
        g.wait_for(b"System poweroff.", 30)
        if g.process.wait(timeout=20) != 0:
            raise RuntimeError(f"{mode}: shutdown failed")
    with vm("cold") as g:
        g.wait_for(b"OS> ", 110)
        g.shell("cat /release-persist", MARKER)
    print(f"PASS {mode}: install, matching versions, userspace and cold persistence", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    parser.add_argument("--mode", choices=MODES, action="append")
    parser.add_argument("--logs", type=Path, required=True)
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--ovmf-code", type=Path, default=Path("/usr/share/edk2/ovmf/OVMF_CODE.fd"))
    parser.add_argument("--ovmf-vars", type=Path, default=Path("/usr/share/edk2/ovmf/OVMF_VARS.fd"))
    args = parser.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    try:
        iso, version = artifact(args.package.resolve())
        print("PASS: ISO checksum and embedded manifest", flush=True)
        with tempfile.TemporaryDirectory(prefix="opertur-candidate-check-") as directory:
            with ThreadPoolExecutor(3) as pool:
                jobs = [pool.submit(check, args, Path(directory), iso, version, mode)
                        for mode in dict.fromkeys(args.mode or MODES)]
                for job in jobs:
                    job.result()
    except (OSError, KeyError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
        parser.exit(1, f"test_iso_candidate: {exc}\n")


if __name__ == "__main__":
    main()
