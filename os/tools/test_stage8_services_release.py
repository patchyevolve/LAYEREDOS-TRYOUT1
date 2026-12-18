#!/usr/bin/env python3
"""Boot the production PID 1/supervisor with real dependency and health fixtures."""
import argparse
from pathlib import Path
import os
import subprocess

from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from stage8_init_image import native_init_seed
from test_service_deps import run
import mk_uefi_disk

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("out",type=Path)
    for name in ("cert","key","vars"):
        p.add_argument("--"+name,required=True,type=Path)
    p.add_argument("--build",action="store_true")
    a=p.parse_args()
    out=a.out.resolve()
    out.mkdir(mode=0o700)
    if a.build:
        subprocess.run(["make","-j2","rootfs","build/kernel-uefi.elf","build/init-c.elf",
                        "build/serviced-c.elf","build/session-console-c.elf",
                        "build/service-deps-fixture-c.elf"],check=True)
    build=Path("build").resolve()
    unsigned=out/"fixture.efi"
    signed=out/"fixture-signed.efi"
    native_loader(build/"kernel-uefi.elf",unsigned,"DISK")
    sign(unsigned,a.cert.resolve(),a.key.resolve(),signed)
    for label in ("worker-exit","health"):
        health=label=="health"
        root=native_init_seed(build,recovery_only=True)
        root["deps-fixture.elf"]=(build/"service-deps-fixture-c.elf").read_bytes()
        root["init.default"]=(
            b"alpha /deps-fixture.elf - 1 notify env:ROLE=alpha"
            +(b" health:1800" if health else b"")
            +b"\nbeta /deps-fixture.elf alpha 0 notify env:ROLE=beta\n"
            b"gamma /deps-fixture.elf beta,independent 0 notify env:ROLE=gamma\n"
            b"independent /deps-fixture.elf - 0 notify env:ROLE=independent\n"
        )
        raw,sfs=out/f"{label}.raw",out/f"{label}.sfs"
        build_boot_sfs(build,sfs,root,total_blocks=8192)
        mk_uefi_disk.DISK_BYTES=2*1024**3
        mk_uefi_disk.build_uefi_disk(None,sfs,raw,None,signed_efi=signed)
        os.environ["OPERTUR_DEPS_HEALTH"]="1" if health else "0"
        run(raw,out/label,(1,16),signed_vars=a.vars.resolve())

if __name__=="__main__":
    main()
