#!/usr/bin/env python3
"""Exercise descriptor lifetime and cwd path resolution on signed disposable disks."""
import argparse
from pathlib import Path
import shutil
import subprocess

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from stage8_init_image import native_init_seed
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM
from test_pkg_signed import openssl


def test(out, build):
    out.mkdir(mode=0o700)
    key,cert,seed,root,disk,unsigned,signed=(out/name for name in
        ("key.pem","cert.pem","seed.json","root.sfs","template.raw","unsigned.efi","signed.efi"))
    openssl("req","-newkey","rsa:2048","-x509","-nodes","-days","3","-sha256",
            "-subj","/CN=OPERtur disposable procfd/","-keyout",key,"-out",cert,stderr=subprocess.DEVNULL)
    try:
        store_with_test_certificate(OVMF/"vars.secboot.json",openssl("x509","-in",cert,"-outform","der"),seed)
        files=native_init_seed(build,recovery_only=True)
        files["proc-fd.elf"]=(build/"proc-fd-c.elf").read_bytes()
        files["cwd-path.elf"]=(build/"cwd-path-c.elf").read_bytes()
        files["proc-memory.elf"]=(build/"proc-memory-c.elf").read_bytes()
        files["maps-source"]=b"".join(bytes((mark,))*4096 for mark in b"ABC")
        build_boot_sfs(build,root,files,total_blocks=8192)
        native_loader(build/"kernel-uefi.elf",unsigned,"DISK")
        sign(unsigned,cert,key,signed)
        mk_uefi_disk.DISK_BYTES=2*1024**3
        mk_uefi_disk.build_uefi_disk(None,root,disk,None,signed_efi=signed)
    finally:
        key.unlink()

    for cpus in (1,16):
        slab,variables=out/f"{cpus}.raw",out/f"{cpus}.json"
        subprocess.run(["cp","--reflink=auto","--sparse=always",disk,slab],check=True)
        shutil.copyfile(seed,variables)
        trace=out/f"{cpus}.log"
        with trace.open("xb") as log,VM(log,slab,variables,cpus) as vm:
            vm.wait_for(SECURE,150)
            boot=vm.wait_for(b"INIT: supervisor exited 0; remaining as reaper",160)
            if cpus>1: assert b"[SMP] 15/15 AP(s) online" in boot
            vm.send(b"echo PROC_FD_GATE\r")
            vm.wait_for(b"\r\nPROC_FD_GATE\r\n",25)
            vm.wait_for(b"OS> ",15)
            vm.send(b"run /hello-dyn.elf\r")
            vm.wait_for(b"hello-dyn ALL TESTS PASSED",45)
            vm.wait_for(b"OS> ",15)
            for _ in range(12):
                vm.send(b"run /proc-fd.elf\r")
                result=vm.wait_for(b"OS> ",45)
                assert b"PROC FD PASS" in result, result[-2000:]
            for _ in range(3):
                vm.send(b"run /cwd-path.elf\r")
                result=vm.wait_for(b"OS> ",45)
                assert b"CWD PATH PASS" in result,result[-2000:]
            for _ in range(3):
                vm.send(b"run /proc-memory.elf\r")
                result=vm.wait_for(b"OS> ",55)
                assert b"PROC MEMORY PASS" in result, result[-2000:]
            vm.send(b"poweroff\r")
            vm.wait_for(b"System poweroff.",60)
            assert vm.process.wait(15)==0
        assert b"KERNEL PANIC" not in trace.read_bytes()
        print(f"PASS {cpus} vCPU: 12 proc descriptor rounds, 3 cwd rounds, 3 memory rounds",flush=True)


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("out",type=Path)
    a=p.parse_args()
    test(a.out.resolve(),Path("build").resolve())
