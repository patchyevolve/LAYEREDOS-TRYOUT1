#!/usr/bin/env python3
"""Install and upgrade system paths over an isolated, temporary HTTPS fixture."""
import argparse
from hashlib import sha256
from pathlib import Path
import shutil
import subprocess
import tempfile
from threading import Thread
import time

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from stage8_init_image import native_init_seed
from test_pkg_signed import openssl
from test_pkg_repo import Fixture, create_credentials
from test_pkg_system_install import make_pkg
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM


def run(out, build, package):
    out.mkdir(mode=0o700)
    with tempfile.TemporaryDirectory(dir=out) as temp:
        scratch=Path(temp)
        data=create_credentials(scratch)
        server=Fixture(data)
        assets={}
        for n in (1,2):
            raw=make_pkg("web-demo",f"{n}.0",[("note","/usr/share/web-demo",f"HTTPS-SYSTEM-V{n}\n".encode())])
            source=scratch/f"demo-{n}.pkg"
            source.write_bytes(raw)
            repo=scratch/f"repo-{n}"
            subprocess.run(["python3","-B","tools/make_pkg_repo.py","--key",str(scratch/"publisher.key"),
                            "--revision",str(9+n),"--expires",str(int(time.time())+3600),
                            "--out",str(repo),str(source)],check=True)
            assets[n]={"/repo/"+p.name:p.read_bytes() for p in (repo/"repo").iterdir()}
        key, cert, seed, root, template, unsigned, signed = (out / suffix for suffix in
            ("key.pem", "cert.pem", "seed.json", "root.sfs", "template.raw", "unsigned.efi", "signed.efi"))
        openssl("req","-newkey","rsa:2048","-x509","-nodes","-days","3","-sha256",
                "-subj","/CN=OPERtur disposable package repository/","-keyout",key,"-out",cert,
                stderr=subprocess.DEVNULL)
        try:
            cfg, ca, pub = data[6:]
            pin=sha256(cfg).hexdigest()
            files=native_init_seed(build,recovery_only=True)
            files.update({"pkg.elf":package.read_bytes(),"publisher.der":pub,"pkg-repo.conf":cfg,
                          "repo-ca.der":ca})
            store_with_test_certificate(OVMF/"vars.secboot.json",
                openssl("x509","-in",cert,"-outform","der"),seed)
            build_boot_sfs(build,root,files,total_blocks=16384)
            native_loader(build/"kernel-uefi.elf",unsigned,"DISK")
            sign(unsigned,cert,key,signed)
            mk_uefi_disk.DISK_BYTES=2*1024**3
            mk_uefi_disk.build_uefi_disk(None,root,template,None,signed_efi=signed)
        finally:
            key.unlink()

        worker=Thread(target=server.serve_forever,daemon=True)
        worker.start()
        try:
            for cpus in (1,16):
                disk,variables=out/f"{cpus}.raw",out/f"{cpus}.json"
                subprocess.run(["cp","--reflink=auto","--sparse=always",template,disk],check=True)
                shutil.copyfile(seed,variables)
                server.mode="command"
                server.command_repo=assets[1]
                server.requests.clear()
                trace=out/f"{cpus}.log"
                with trace.open("xb") as log, VM(log,disk,variables,cpus,
                         repository_port=server.server_address[1]) as vm:
                    vm.wait_for(SECURE,150)
                    boot=vm.wait_for(b"SERVICED: finished successfully",180)
                    if cpus>1: assert b"[SMP] 15/15 AP(s) online" in boot
                    vm.wait_for(b"INIT: supervisor exited 0; remaining as reaper",35)
                    vm.send(b"echo HTTPS_PACKAGE_GATE\r")
                    vm.wait_for(b"\r\nHTTPS_PACKAGE_GATE\r\n",35)
                    vm.wait_for(b"OS> ",20)

                    def cmd(text, expect=None):
                        vm.send(text.encode()+b"\r")
                        output=vm.wait_for(b"OS> ",145)
                        assert expect is None or expect.encode() in output,(text,output[-2500:])

                    cmd("mkdir /packages")
                    cmd("mkdir /pkg-keys")
                    cmd("cp /publisher.der /pkg-keys/publisher.der","cp:")
                    cmd(f"run /pkg.elf repo-trust {pin}","fingerprint enrolled")
                    cmd("run /pkg.elf install web-demo","installed system package web-demo")
                    cmd("cat /usr/share/web-demo","HTTPS-SYSTEM-V1")
                    server.command_repo=assets[2]
                    cmd("run /pkg.elf upgrade web-demo","upgraded system package web-demo")
                    cmd("cat /usr/share/web-demo","HTTPS-SYSTEM-V2")
                    cmd("run /pkg.elf rollback web-demo","rolled back system package web-demo")
                    cmd("cat /usr/share/web-demo","HTTPS-SYSTEM-V1")
                    cmd("run /pkg.elf upgrade web-demo","newer than the previous version")
                    vm.send(b"poweroff\r")
                    vm.wait_for(b"System poweroff.",60)
                    assert vm.process.wait(15)==0
                assert b"KERNEL PANIC" not in trace.read_bytes()
                paths={req[1] for req in server.requests}
                assert {"/repo/index","/repo/index.sig","/repo/web-demo-1.0.pkg",
                        "/repo/web-demo-2.0.pkg"}.issubset(paths),paths
                print(f"PASS {cpus} vCPU: signed HTTPS install, upgrade and rollback on system paths",flush=True)
        finally:
            server.shutdown()
            server.server_close()
            worker.join(timeout=5)


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--pkg",required=True,type=Path)
    p.add_argument("--out",required=True,type=Path)
    a=p.parse_args()
    run(a.out.resolve(),Path("build").resolve(),a.pkg.resolve())
