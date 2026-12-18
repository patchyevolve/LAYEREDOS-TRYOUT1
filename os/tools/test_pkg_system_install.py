#!/usr/bin/env python3
"""Signed native system package transactions on disposable Secure Boot NVMe."""
import argparse
from hashlib import sha256
from io import BytesIO
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

import mk_uefi_disk
from mk_secure_diag_iso import sign
from mk_secure_install_iso import native_loader
from mksfs import build_boot_sfs
from stage8_init_image import native_init_seed
from test_pkg_signed import DOMAIN, openssl, ustar
from test_secure_diag import store_with_test_certificate
from test_service_log_rotation import OVMF, SECURE, VM, executable


def make_pkg(name, version, contents):
    metadata = f"[package]\nname={name}\nversion={version}\nformat=system\n[files]\n"
    metadata += "".join(f"{member}={destination}\n" for member, destination, _ in contents)
    raw = BytesIO()
    with tarfile.open(fileobj=raw, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for path, body in [("metadata.ini", metadata.encode())] + [
                (f"data/{member}", body) for member, _, body in contents]:
            info = tarfile.TarInfo(path)
            info.size = len(body)
            tar.addfile(info, BytesIO(body))
    return raw.getvalue()


def run(out, work, pkg):
    out.mkdir(mode=0o700)
    key, cert, seed, root, template, unsigned, signed = (out / suffix for suffix in
        ("key.pem", "cert.pem", "seed.json", "root.sfs", "template.raw", "unsigned.efi", "signed.efi"))
    openssl("req", "-newkey", "rsa:2048", "-x509", "-nodes",
            "-days", "3", "-sha256", "-subj", "/CN=OPERtur disposable signed paths/",
            "-keyout", key, "-out", cert, stderr=subprocess.DEVNULL)
    exe_path=out/"system-app-fixture.elf"
    subprocess.run(["strip","--strip-debug","-o",str(exe_path),str(work/"hello-c.elf")],check=True)
    exe=exe_path.read_bytes()
    files = native_init_seed(work, recovery_only=True)
    files.update({"pkg.elf":pkg.read_bytes(), "keep.txt":b"UNMANAGED-TREE-CONTENT\n"})
    archives = {
        "one":make_pkg("syshello","1.0",[("app","/usr/bin/syshello",exe),
                                        ("help","/usr/share/doc/syshello",b"SYSTEM-VERSION-ONE\n")]),
        "two":make_pkg("syshello","2.0",[("app","/usr/bin/syshello",exe),
                                        ("help","/usr/share/doc/syshello",b"SYSTEM-VERSION-TWO\n")]),
        "collision":make_pkg("conflict","1.0",[("bad","/usr/share/doc/syshello",b"NEVER\n")]),
        "extra":make_pkg("independent","1.0",[("info","/usr/share/independent",b"OTHER-OWNED-FILE\n")]),
        "legacy":ustar("legacy",[("data/payload",b"LEGACY-PAYLOAD\n")]),
    }
    try:
        store_with_test_certificate(OVMF/"vars.secboot.json",
            openssl("x509","-in",cert,"-outform","der"),seed)
        with tempfile.TemporaryDirectory(dir=out) as t:
            publisher = Path(t)/"publisher.pem"
            openssl("genpkey","-algorithm","RSA","-pkeyopt","rsa_keygen_bits:3072",
                    "-out",publisher,stderr=subprocess.DEVNULL)
            files["publisher.der"] = openssl("rsa","-in",publisher,"-RSAPublicKey_out",
                                              "-outform","DER",stderr=subprocess.DEVNULL)
            for name, blob in archives.items():
                files[name+".pkg"] = blob
                files[name+".sig"] = openssl("dgst","-sha256","-sign",publisher,
                    "-sigopt","rsa_padding_mode:pss","-sigopt","rsa_pss_saltlen:digest",
                    "-sigopt","rsa_mgf1_md:sha256",input=DOMAIN+blob)
        pin = sha256(files["publisher.der"]).hexdigest()
        build_boot_sfs(work,root,files,total_blocks=16384)
        native_loader(work/"kernel-uefi.elf",unsigned,"DISK")
        sign(unsigned,cert,key,signed)
        mk_uefi_disk.DISK_BYTES=2*1024**3
        mk_uefi_disk.build_uefi_disk(None,root,template,None,signed_efi=signed)
    finally:
        key.unlink()

    def cmd(vm,line,marker=None):
        vm.send(line.encode()+b"\r")
        out=vm.wait_for(b"OS> ",120)
        assert marker is None or marker.encode() in out, (line, out[-2000:])
        return out

    def signed_cmd(action,name,sig=None):
        return f"run /pkg.elf {action} /{name}.pkg /{sig or name}.sig publisher {pin}"

    for cpus in (1,16):
        disk, variables=out/f"{cpus}.raw",out/f"{cpus}.json"
        subprocess.run(["cp","--reflink=auto","--sparse=always",template,disk],check=True)
        shutil.copyfile(seed,variables)
        for phase in (1,2,3,4,5):
            trace=out/f"{cpus}-{phase}.log"
            with trace.open("xb") as log, VM(log,disk,variables,cpus) as vm:
                vm.wait_for(SECURE,150)
                boot=vm.wait_for(b"SERVICED: finished successfully",180)
                if cpus>1: assert b"[SMP] 15/15 AP(s) online" in boot
                # Init emits this asynchronous line after serviced exits;
                # do not let it split the synchronization echo's bytes.
                vm.wait_for(b"INIT: supervisor exited 0; remaining as reaper",35)
                vm.send(b"echo SYSTEM_PACKAGE_GATE\r")
                vm.wait_for(b"\r\nSYSTEM_PACKAGE_GATE\r\n",30)
                vm.wait_for(b"OS> ",20)
                if phase==1:
                    cmd(vm,"mkdir /pkg-keys")
                    cmd(vm,"mkdir /packages")
                    cmd(vm,"cp /publisher.der /pkg-keys/publisher.der","cp:")
                    cmd(vm,"mkdir /usr")
                    cmd(vm,"cp /keep.txt /usr/keep.txt","cp:")
                    cmd(vm,signed_cmd("install-signed","one"),"store unavailable, occupied, or full")
                    cmd(vm,"cat /usr/keep.txt","UNMANAGED-TREE-CONTENT")
                    cmd(vm,"rm /usr/keep.txt")
                    cmd(vm,"rmdir /usr")
                    digest=sha256(archives["one"]).hexdigest()
                    cmd(vm,f"run /pkg.elf install /one.pkg {digest}","require a trusted publisher")
                    cmd(vm,signed_cmd("install-signed","one","two"),"publisher signature rejected")
                    cmd(vm,signed_cmd("install-signed","one"),"installed system package syshello")
                    cmd(vm,signed_cmd("install-signed","collision"),"owned by syshello")
                    cmd(vm,signed_cmd("install-signed","extra"),"installed system package independent")
                    cmd(vm,signed_cmd("install-signed","legacy"),"installed legacy")
                    cmd(vm,"run /usr/bin/syshello","malloc_test: PASS")
                    cmd(vm,"run /pkg.elf info syshello","/usr/bin/syshello")
                    cmd(vm,"run /pkg.elf list","system package independent 1.0")
                cmd(vm,"cat /usr/share/doc/syshello",
                    "SYSTEM-VERSION-ONE" if phase<4 else ("SYSTEM-VERSION-TWO" if phase==4 else "not found"))
                cmd(vm,"cat /usr/share/independent","OTHER-OWNED-FILE")
                cmd(vm,"cat /packages/legacy","LEGACY-PAYLOAD")
                if phase<4:
                    vm.send(signed_cmd(f"system-cut{phase}","two").encode()+b"\r")
                    vm.wait_for(f"SYSTEM-PKG CUT {phase}".encode(),120)
                    assert executable(vm.process.pid)=="qemu-system-x86_64"
                    vm.cut()
                    vm.process.wait(15)
                elif phase==4:
                    cmd(vm,"run /pkg.elf rollback syshello","rolled back system package syshello")
                    cmd(vm,"cat /usr/share/doc/syshello","SYSTEM-VERSION-ONE")
                    cmd(vm,"run /pkg.elf remove syshello","removed system package syshello")
                    cmd(vm,"cat /usr/share/doc/syshello","not found")
                    cmd(vm,"cat /usr/share/independent","OTHER-OWNED-FILE")
                    cmd(vm,"cat /packages/legacy","LEGACY-PAYLOAD")
                    vm.send(b"poweroff\r")
                    vm.wait_for(b"System poweroff.",60)
                    assert vm.process.wait(15)==0
                else:
                    cmd(vm,"cat /var/pkg/db/g00000001/tree/share/doc/syshello","SYSTEM-VERSION-ONE")
                    cmd(vm,"mkdir /var/pkg/db/g00000004")
                    cmd(vm,"cp /keep.txt /var/pkg/db/g00000004/foreign","cp:")
                    cmd(vm,signed_cmd("install-signed","one"),"installed system package syshello")
                    cmd(vm,"cat /var/pkg/db/g00000001/tree/share/doc/syshello","not found")
                    cmd(vm,"cat /var/pkg/db/g00000004/foreign","UNMANAGED-TREE-CONTENT")
                    for _ in range(14):
                        cmd(vm,"run /pkg.elf rollback syshello","rolled back system package syshello")
                    cmd(vm,"cat /usr/share/doc/syshello","SYSTEM-VERSION-ONE")
                    cmd(vm,signed_cmd("upgrade-signed","two"),"upgraded system package syshello")
                    cmd(vm,"cat /usr/share/doc/syshello","SYSTEM-VERSION-TWO")
                    cmd(vm,"cat /usr/share/independent","OTHER-OWNED-FILE")
                    vm.send(b"poweroff\r")
                    vm.wait_for(b"System poweroff.",60)
                    assert vm.process.wait(15)==0

            assert b"KERNEL PANIC" not in trace.read_bytes()
        print(f"PASS {cpus} vCPU: signed paths, conflict/trust refusal, three actual cuts, bank reuse, reclamation, rollback and removal",flush=True)


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--pkg",required=True,type=Path)
    p.add_argument("--out",required=True,type=Path)
    a=p.parse_args()
    run(a.out.resolve(),Path("build").resolve(),a.pkg.resolve())
