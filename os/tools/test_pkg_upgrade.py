#!/usr/bin/env python3
"""Signed two-generation upgrade/rollback acceptance in one disposable VM."""
import argparse
from hashlib import sha256
from pathlib import Path
import os
import shlex
import shutil
import socket
import subprocess
from tempfile import TemporaryDirectory
from threading import Thread
import time

from mk_bios_iso import build
from mksfs import build_boot_sfs
from test_bios_iso import Guest
from test_service_log_rotation import VM as SecureFixtureVM
from test_guest_console import recover_guest
from test_pkg_repo import ADDR, OVMF, PORT, Fixture, Handler, create_credentials


class Upgrade(Handler):
    def do_GET(self):
        s=self.server
        mode=s.mode
        s.requests.append((mode,self.path))
        assets=s.repos["v2" if mode in ("interrupted","tampered") else mode]
        data=assets.get(self.path)
        if data is None:
            self.send_error(404)
            return
        head=f"HTTP/1.0 200 OK\r\nContent-Length: {len(data)}\r\n\r\n".encode()
        if self.path=="/repo/depbase-2.0.pkg":
            if mode=="interrupted":
                self.wfile.write(head+data[:700])
                self.connection.shutdown(socket.SHUT_RDWR)
                return
            if mode=="tampered":
                data=data[:-1]+bytes([data[-1]^1])
        self.wfile.write(head+data)


def repos(root,a):
    result={}
    for mode,rev,source in (("v1",10,a.v1),("v2",11,a.v2)):
        out=root/mode
        subprocess.run(["python3","-B","tools/make_pkg_repo.py","--key",root/"publisher.key",
                        "--revision",str(rev),"--expires",str(int(time.time())+86400),
                        "--out",out,*[source/f"{name}.pkg" for name in ("dep-app","depmath","depbase")]],
                       check=True)
        result[mode]={"/repo/"+f.name:f.read_bytes() for f in (out/"repo").iterdir()}
    return result


def run(a,iso,server,pin,secure_seed=None):
    secure = secure_seed is not None
    disk,var,launcher=(a.out/n for n in ("disk.raw","vars.fd","qemu"))
    with disk.open("xb") as f: f.truncate(a.disk_mib*1024**2)
    def guest(log,media=None):
        firmware=(OVMF/"OVMF_CODE.fd",var)
        opts=""
        port=server.server_address[1]
        if secure:
            shutil.copyfile(secure_seed,var)
            return SecureFixtureVM(log,disk,var,a.cpus,media,repository_port=None if media else port)
        shutil.copyfile(OVMF/"OVMF_VARS.fd",var)
        rule=shlex.quote(f"user,id=repo,restrict=on,guestfwd=tcp:{ADDR}:{PORT}-cmd:nc 127.0.0.1 {port}")
        net="" if media else f"-netdev {rule} -device e1000,netdev=repo"
        launcher.write_text(f'#!/bin/sh\nexec {shlex.quote(os.getenv("QEMU","qemu-system-x86_64"))} "$@" '
                            f'-smp {a.cpus} -cpu qemu64,+rdrand -rtc base=utc,clock=host {net} {opts}\n')
        launcher.chmod(0o700)
        return Guest(log,str(launcher),disk,media,nvme=True,nvme_serial="opertur-install",
                     firmware=firmware,memory=1024 if a.cpus==16 else 512,
                     stay_on_shutdown=False,accel="tcg,thread=multi")
    def cmd(g,command,expected,retry=False):
        for _ in range(3 if retry else 1):
            g.send(command.encode()+b"\r")
            result=g.wait_for(b"OS> ",155)
            if expected in result: return result
            if b"result=-27648 certificate_flags=0" not in result: break
        raise AssertionError((command,expected,result[-2200:]))
    def ready(g):
        log=g.wait_for(b"[DHCP] Configuration complete",190)
        if a.cpus==16: assert b"[SMP] 15/15 AP(s) online" in log
        if secure:
            assert b"[BOOT] Loader: native UEFI (Secure Boot enforced by loader)" in log
            assert b"[BOOT] Firmware: UEFI (serial disk mode)" in log
            assert f"[BOOT] Source revision: {a.revision}".encode() in log
            g.wait_for(b"Try version or help.",130)
            # This secure fixture boots native init without the session console.
            # Let its empty supervisor finish before probing the UART.
            g.wait_for(b"SERVICED: finished successfully",90)
            g.wait_for(b"INIT: supervisor exited 0; remaining as reaper",45)
        else:
            g.wait_for(b"Try version or help.",130)
        g.send(b"echo UPGRADE_GATE_READY\r")
        g.wait_for(b"\r\nUPGRADE_GATE_READY\r\n",45); recover_guest(g)
        if secure:
            # Init and the supervisor write asynchronously to the same UART.
            # Retry the read-only query when a line is interrupted; keep the
            # PID, thread count and state checks on one complete response.
            for _ in range(4):
                g.send(b"cat /proc/1/status\r")
                status = g.wait_for(b"OS> ",45)
                if (all(x in status for x in (b"Name:\tinit",b"Pid:\t1\r\n",b"Threads:\t1")) and
                    any(x in status for x in (b"State:\tR (running)",b"State:\tS (sleeping)"))):
                    break
            else:
                raise AssertionError(("could not verify running native PID 1",status))

    def shutdown(g):
        g.send(b"poweroff\r")
        assert b"[POWER] Block cache synced" in g.wait_for(b"System poweroff.",90)
        assert g.process.wait(timeout=25)==0
    def version(g,value):
        out=cmd(g,"dep-app",f"dep-app: computed {value}".encode())
        assert b"DEPENDENCY-APP PASS" in out,out
        cmd(g,"run /pkg.elf info dep-app",b"installed app dep-app "+(b"1.0" if value==42 else b"2.0"))
    def cut(g,point):
        g.send(f"run /pkg.elf upgrade-cut{point} dep-app\r".encode())
        g.wait_for(f"PKG DEP CUT {point}".encode(),155)
        if secure: g.cut()
        else: g.process.kill()
        g.process.wait(timeout=25)
    with (a.out/"install.log").open("wb") as log,guest(log,iso) as g:
        if secure:
            g.wait_for(b"[BOOT] Loader: native UEFI (Secure Boot enforced by loader)",120)
            g.wait_for(f"[BOOT] Source revision: {a.revision}".encode())
        else:
            g.wait_for(b"The highlighted entry",120);g.send(b"n")
        g.wait_for(b"Type exactly INSTALL UEFI nvme0",150);g.send(b"INSTALL UEFI nvme0\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO",540)
    with (a.out/"boot-1.log").open("wb") as log,guest(log) as g:
        ready(g)
        if secure:
            cmd(g,"version",f"Source revision: {a.revision}".encode())
        cmd(g,"mkdir /packages",b"mkdir /packages")
        cmd(g,"mkdir /pkg-keys",b"mkdir /pkg-keys")
        cmd(g,"cp /publisher.der /pkg-keys/publisher.der",b"cp:")
        cmd(g,f"run /pkg.elf repo-trust {pin}",b"fingerprint enrolled")
        cmd(g,"run /pkg.elf upgrade dep-app",b"no managed app installed",retry=True)
        installer="/legacy-pkg.elf" if a.legacy_pkg else "/pkg.elf"
        cmd(g,f"run {installer} install dep-app",b"installed app dep-app 1.0",retry=True)
        version(g,42)
        cmd(g,"run /pkg.elf rollback dep-app",b"rollback unavailable")
        if a.crash:
            server.mode="v2";cut(g,1)
        else:
            server.mode="interrupted"
            cmd(g,"run /pkg.elf upgrade dep-app",b"HTTPS or response rejected")
            assert ("interrupted","/repo/depbase-2.0.pkg") in server.requests
            version(g,42)
            server.mode="tampered"
            cmd(g,"run /pkg.elf upgrade dep-app",b"downloaded package digest mismatch",retry=True)
            version(g,42)
            server.mode="v2"
            cmd(g,"run /pkg.elf upgrade dep-app",b"upgraded app dep-app 2.0",retry=True)
            version(g,84)
            shutdown(g)
    if a.crash:
        with (a.out/"cut-before.log").open("wb") as log,guest(log) as g:
            ready(g);version(g,42)
            candidate=1 if a.legacy_pkg else 2
            cmd(g,f"run /packages/.deps/dep-app/g{candidate:08x}/app.elf",b"app has not been activated")
            cmd(g,"rm /pkg-repo.lock",b"rm /pkg-repo.lock")
            cut(g,3)
        with (a.out/"cut-torn.log").open("wb") as log,guest(log) as g:
            ready(g);version(g,42)
            cmd(g,"rm /pkg-repo.lock",b"rm /pkg-repo.lock")
            cut(g,2)
    with (a.out/"boot-2.log").open("wb") as log,guest(log) as g:
        ready(g);version(g,84)
        if a.crash:
            cmd(g,"rm /pkg-repo.lock",b"rm /pkg-repo.lock")
            suffix=" from predecessor flat install" if a.legacy_pkg else ""
            print("PASS abrupt stop before switch and mid-record kept v1; stop after switch kept complete v2"+suffix,flush=True)
        cmd(g,"run /pkg.elf remove depbase",b"dependency depbase is required by dep-app")
        cmd(g,"run /pkg.elf rollback dep-app",b"rolled back app dep-app to 1.0")
        version(g,42)
        server.mode="v1"
        cmd(g,"run /pkg.elf upgrade dep-app",b"repository index rollback or conflicting revision",retry=True)
        version(g,42)
        server.mode="v2"
        cmd(g,"run /pkg.elf upgrade dep-app",b"upgrade must be a newer numeric version",retry=True)
        shutdown(g)
    with (a.out/"boot-3.log").open("wb") as log,guest(log) as g:
        ready(g);version(g,42)
        cmd(g,"run /pkg.elf rollback dep-app",b"rolled back app dep-app to 2.0")
        version(g,84)
        cmd(g,"run /pkg.elf remove dep-app",b"removed app dep-app")
        cmd(g,"dep-app",b"Unknown command: dep-app")
        cmd(g,"run /pkg.elf list",b"0 verified package(s)")
        shutdown(g)
    if not a.crash:
        print("PASS interrupted and tampered upgrades left v1 runnable; valid v2 switched the complete closure",flush=True)
    print("PASS local rollback survives reboot, retains the other version and does not permit repository replay",flush=True)
    print(f"PASS managed app upgrades on {a.cpus} CPUs / {a.disk_mib} MiB disk",flush=True)


def reject_media(a, root, iso, efi, seed):
    from mk_secure_diag_iso import package
    from test_secure_diag import VM
    marker = b"OPERtur: Secure Boot enforcement active;"
    broken, damaged = root/"broken.iso", root/"broken.efi"
    image = bytearray(efi.read_bytes())
    idx = image.index(b"EFI PART")
    image[idx] ^= 1  # Signed disk-template bytes, not the signature table.
    damaged.write_bytes(image)
    package(damaged, broken, installer=True)
    for name, medium, template in (("untrusted",iso,OVMF/"vars.secboot.json"),
                                   ("tampered",broken,seed)):
        var = root/(name+".json")
        shutil.copyfile(template,var)
        logpath = a.out/(name+".log")
        with logpath.open("wb") as log, VM(os.getenv("QEMU","qemu-system-x86_64"),
                OVMF/"OVMF.qemuvars.fd",log,medium,var,usb=False,disk=None) as g:
            g.wait_for(b"Access Denied",70)
        if marker in logpath.read_bytes():
            raise RuntimeError(name+": firmware executed a rejected installer")
        print("PASS Secure Boot firmware rejected "+name+" ISO",flush=True)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    for arg in ("pkg","v1","v2","out"): p.add_argument("--"+arg,type=Path,required=True)
    p.add_argument("--cpus",type=int,choices=(1,16),default=16)
    p.add_argument("--disk-mib",type=int,choices=(128,2048),default=128)
    p.add_argument("--crash",action="store_true",help="requires a separate test-hook package executable")
    p.add_argument("--legacy-pkg",type=Path,help="install v1 with the verified predecessor package executable")
    p.add_argument("--secure",action="store_true",help="test the signed native installer and disk boot")
    p.add_argument("--revision",help="expected boot source revision with --secure")
    a=p.parse_args()
    if a.secure and not a.revision:
        p.error("--secure requires --revision")
    a.pkg,a.v1,a.v2,a.out=(v.resolve() for v in (a.pkg,a.v1,a.v2,a.out))
    legacy=a.legacy_pkg.resolve() if a.legacy_pkg else None
    a.out.mkdir()
    os.chdir(Path(__file__).resolve().parent.parent)
    with TemporaryDirectory(dir=a.out,prefix="fixture-keys-") as temp:
        root=Path(temp); data=create_credentials(root); cfg,ca,key=data[6:]
        work=Path("build").resolve()
        files={"pkg.elf":a.pkg.read_bytes(),"pkg-repo.conf":cfg,"repo-ca.der":ca,"publisher.der":key}
        if legacy: files["legacy-pkg.elf"]=legacy.read_bytes()
        if a.secure:
            files.update({"init.autostart":b"enabled\n",
                          "init.default":b"# No services configured in the fixture.\n",
                          "init.elf":(work/"init-c.elf").read_bytes(),
                          "serviced.elf":(work/"serviced-c.elf").read_bytes()})

        build_boot_sfs(work,a.out/"fixture.sfs",files,total_blocks=8192)
        iso=a.out/"fixture.iso"
        seed = None
        if a.secure:
            from mk_secure_install_iso import build as build_secure
            from test_secure_diag import store_with_test_certificate
            private, cert = root/"uefi.key", root/"uefi.pem"
            subprocess.run(["openssl","req","-new","-newkey","rsa:3072","-x509","-nodes",
                            "-sha256","-days","3","-subj","/CN=OPERtur isolated UEFI fixture/",
                            "-keyout",private,"-out",cert],check=True,stderr=subprocess.DEVNULL)
            der = subprocess.check_output(["openssl","x509","-in",cert,"-outform","der"])
            seed = root/"trusted.json"
            efi = root/"installer.efi"
            store_with_test_certificate(OVMF/"vars.secboot.json",der,seed)
            build_secure(work/"kernel-uefi.elf",a.out/"fixture.sfs",iso,cert,private,efi_copy=efi)
            reject_media(a, root, iso, efi, seed)
        else:
            build(work/"kernel.elf",a.out/"fixture.sfs",iso,Path("boot/grub.cfg").resolve(),uefi_kernel=work/"kernel-uefi.elf")
        with Fixture(data) as server:
            server.RequestHandlerClass=Upgrade; server.mode="v1"; server.repos=repos(root,a)
            worker=Thread(target=server.serve_forever,daemon=True); worker.start()
            try: run(a,iso,server,sha256(cfg).hexdigest(),seed)
            finally: server.shutdown()


if __name__=="__main__":
    main()
