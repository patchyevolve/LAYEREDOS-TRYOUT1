#!/usr/bin/env python3
"""Build a versioned VM installer from an exact Git commit, never the worktree."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tarfile
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parent.parent.parent


def run(*args, **kwargs):
    return subprocess.run(args, check=True, **kwargs)


def package(args):
    commit = run("git", "-C", ROOT, "rev-parse", "--verify", "--end-of-options", f"{args.ref}^{{commit}}",
                 capture_output=True, text=True).stdout.strip()
    out = args.out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix="opertur-source-") as source, TemporaryDirectory(
            prefix=".opertur-package-", dir=out) as staging:
        src, stage = Path(source), Path(staging)
        archive = subprocess.Popen(["git", "-C", ROOT, "archive", commit], stdout=subprocess.PIPE)
        with archive.stdout, tarfile.open(fileobj=archive.stdout, mode="r|*") as tar:
            tar.extractall(src, filter="data")
        if archive.wait():
            raise RuntimeError("could not archive the requested source commit")
        osdir = src / "os"
        version = run("python3", "-B", "-c", "from version_info import version; print(version())",
                      cwd=osdir / "tools", text=True, capture_output=True).stdout.strip()
        if not re.fullmatch(r"[0-9][0-9.]*-rc\.[1-9][0-9]*", version):
            raise ValueError("packaging must use an explicit release-candidate version")
        stem = f"opertur-try1-{version}-x86_64-vm"
        dest = out / stem
        if dest.exists() or dest.is_symlink():
            raise FileExistsError(f"{dest} already exists; bump the candidate version instead")
        iso = stage / f"{stem}.iso"
        manifest = stage / "OPERTUR-RELEASE.json"
        manifest.write_text(json.dumps({
            "project": "OPERtur TRY1",
            "version": version,
            "source_commit": commit,
            "artifact": iso.name,
            "architecture": "x86_64",
            "channel": "release-candidate",
            "scope": "VM installer/live ISO; BIOS and UEFI; unsigned",
            "validation": "Packaging is not certification. Consult test results for this exact artifact."
        }, indent=2) + "\n")
        run("make", "-C", osdir, f"-j{args.jobs}", "build/kernel.elf", "build/kernel-uefi.elf", "rootfs")
        run("python3", "-B", osdir / "tools/mk_bios_iso.py", osdir / "build/kernel.elf",
            osdir / "build/root.sfs", iso, osdir / "boot/grub.cfg", "--uefi-kernel",
            osdir / "build/kernel-uefi.elf", "--release-info", manifest)
        with iso.open("rb") as f:
            checksum = hashlib.file_digest(f, "sha256").hexdigest()
        (stage / "SHA256SUMS").write_text(f"{checksum}  {iso.name}\n")
        # Reserve the destination without allowing an earlier candidate to be replaced.
        dest.mkdir()
        try:
            for filename in (manifest.name, "SHA256SUMS", iso.name):
                (stage / filename).rename(dest / filename)
        except BaseException:
            for filename in (manifest.name, "SHA256SUMS", iso.name):
                (dest / filename).unlink(missing_ok=True)
            dest.rmdir()
            raise
        print(f"VM release candidate: {dest / iso.name}")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--ref", default="HEAD", help="committed source revision")
    p.add_argument("--out-dir", type=Path, default=ROOT / "os/releases")
    p.add_argument("--jobs", type=int, default=6)
    args = p.parse_args()
    if not 1 <= args.jobs <= 32:
        p.error("jobs must be between 1 and 32")
    try:
        package(args)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"package_iso: {exc}\n")


if __name__ == "__main__":
    main()
