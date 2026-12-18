#!/usr/bin/env python3
"""Acceptance for signed native dependencies in an isolated disposable guest."""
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
from test_pkg_repo import ADDR, OVMF, PORT, Fixture, Handler, create_credentials


class Dependencies(Handler):
    def do_GET(self):
        s = self.server
        mode = s.mode
        s.requests.append((mode, self.path))
        data = s.repos["good" if mode == "interrupted" else mode].get(self.path)
        if data is None:
            self.send_error(404)
            return
        # One TLS write for small objects reduces split-record fixture races.
        head = f"HTTP/1.0 200 OK\r\nContent-Length: {len(data)}\r\n\r\n".encode()
        if mode == "interrupted" and self.path == "/repo/depbase-1.0.pkg":
            self.wfile.write(head + data[:700])
            self.connection.shutdown(socket.SHUT_RDWR)
        else:
            self.wfile.write(head + data)


def fixtures(root, example):
    def run(*args):
        subprocess.run(args, check=True)
    maker = ("python3", "-B", "tools/make_command_pkg.py")
    app, math, base = (example/f"{name}.pkg" for name in ("dep-app","depmath","depbase"))
    cycle_so=root/"cycle.so"; next_so=root/"depbase-2.0.so"
    run("ld","-nostdlib","-shared","-z","max-page-size=0x1000","-soname","depbase-1.0.so",
        "-o",cycle_so,example/"base.o",example/"depmath-1.0.so")
    run("ld","-nostdlib","-shared","-z","max-page-size=0x1000","-soname","depbase-2.0.so",
        "-o",next_so,example/"base.o")
    for sof in (cycle_so,next_so): run("strip","--strip-all",sof)
    cycle, nxt = root/"cycle.pkg", root/"next.pkg"
    run(*maker,"--kind","library","--requires","depmath=1.0","depbase","1.0",cycle_so,cycle)
    run(*maker,"--kind","library","depbase","2.0",next_so,nxt)
    modes = {}
    for k,(name,packages) in enumerate((("missing",(app,math)),("conflict",(app,math,nxt)),
                                        ("cycle",(app,math,cycle)),("good",(app,math,base)))):
        out=root/name
        run("python3","-B","tools/make_pkg_repo.py","--key",root/"publisher.key","--revision",str(10+k),
            "--expires",str(int(time.time())+86400),"--out",out,*packages)
        modes[name]={"/repo/"+p.name: p.read_bytes() for p in (out/"repo").iterdir()}
    return modes


def run(a, iso, server, pin):
    disk, var, launcher=(a.out/n for n in ("disk.raw","vars.fd","qemu"))
    with disk.open("xb") as f: f.truncate(a.disk_mib*1024**2)
    def guest(log,media=None):
        shutil.copyfile(OVMF/"OVMF_VARS.fd",var)
        port=server.server_address[1]
        rule=shlex.quote(f"user,id=repo,restrict=on,guestfwd=tcp:{ADDR}:{PORT}-cmd:nc 127.0.0.1 {port}")
        net="" if media else f"-netdev {rule} -device e1000,netdev=repo"
        launcher.write_text(f'#!/bin/sh\nexec {shlex.quote(os.getenv("QEMU","qemu-system-x86_64"))} "$@" '
                            f'-smp {a.cpus} -cpu qemu64,+rdrand -rtc base=utc,clock=host {net}\n')
        launcher.chmod(0o700)
        return Guest(log,str(launcher),disk,media,nvme=True,nvme_serial="opertur-install",
                     firmware=(OVMF/"OVMF_CODE.fd",var),memory=1024 if a.cpus==16 else 512,
                     stay_on_shutdown=False,accel="tcg,thread=multi")
    def cmd(g,command,expected,retry=False):
        for _ in range(3 if retry else 1):
            g.send(command.encode()+b"\r")
            result=g.wait_for(b"OS> ",155)
            if expected in result: return result
            if b"result=-27648 certificate_flags=0" not in result: break
        raise AssertionError((command,expected,result[-2200:]))
    def install(g,mode,expected):
        server.mode=mode
        print(f"dependency case: {mode}",flush=True)
        cmd(g,"run /pkg.elf install dep-app",expected,retry=mode!="interrupted")
    def ready(g):
        log=g.wait_for(b"[DHCP] Configuration complete",190)
        if a.cpus==16: assert b"[SMP] 15/15 AP(s) online" in log
        g.wait_for(b"Try version or help.",130)
        g.send(b"echo DEP_GATE_READY\r")
        g.wait_for(b"\r\nDEP_GATE_READY\r\n",45)
        g.wait_for(b"OS> ",45)
    def shutdown(g):
        g.send(b"poweroff\r")
        assert b"[POWER] Block cache synced" in g.wait_for(b"System poweroff.",90)
        assert g.process.wait(timeout=25)==0
    with (a.out/"install.log").open("wb") as log, guest(log,iso) as g:
        g.wait_for(b"The highlighted entry",120); g.send(b"n")
        g.wait_for(b"Type exactly INSTALL UEFI nvme0",150); g.send(b"INSTALL UEFI nvme0\r")
        g.wait_for(b"Installation complete. Power off, remove the ISO",360)
    if a.crash:
        server.mode="good"
        def cut(g,point):
            g.send(f"run /pkg.elf dep-cut{point} dep-app\r".encode())
            g.wait_for(f"PKG DEP CUT {point}".encode(),155)
            g.process.kill()
            g.process.wait(timeout=25)
        with (a.out/"cut-1.log").open("wb") as log, guest(log) as g:
            ready(g)
            cmd(g,"mkdir /packages",b"mkdir /packages")
            cmd(g,"mkdir /pkg-keys",b"mkdir /pkg-keys")
            cmd(g,"cp /publisher.der /pkg-keys/publisher.der",b"cp:")
            cmd(g,f"run /pkg.elf repo-trust {pin}",b"fingerprint enrolled")
            cut(g,1)
        with (a.out/"cut-2.log").open("wb") as log, guest(log) as g:
            ready(g)
            cmd(g,"dep-app",b"Unknown command: dep-app")
            cmd(g,"run /packages/.deps/dep-app/g00000001/app.elf",b"app has not been activated")
            cmd(g,"run /pkg.elf list",b"0 verified package(s)")
            # QEMU was killed; no original installer is alive to own this lock.
            cmd(g,"rm /pkg-repo.lock",b"rm /pkg-repo.lock")
            cut(g,2)
        with (a.out/"cut-3.log").open("wb") as log, guest(log) as g:
            ready(g)
            cmd(g,"dep-app",b"DEPENDENCY-APP PASS")
            cmd(g,"run /pkg.elf list",b"1 verified package(s)")
            cmd(g,"rm /pkg-repo.lock",b"rm /pkg-repo.lock")
            cmd(g,"run /pkg.elf remove dep-app",b"removed app dep-app")
            shutdown(g)
        print("PASS hard stop before activation left no runnable app; hard stop after activation preserved the complete app",flush=True)
        return
    with (a.out/"boot-1.log").open("wb") as log, guest(log) as g:
        ready(g)
        cmd(g,"run /hello-dyn.elf",b"hello-dyn ALL TESTS PASSED")
        cmd(g,"mkdir /packages",b"mkdir /packages")
        cmd(g,"mkdir /pkg-keys",b"mkdir /pkg-keys")
        cmd(g,"cp /publisher.der /pkg-keys/publisher.der",b"cp:")
        cmd(g,f"run /pkg.elf repo-trust {pin}",b"fingerprint enrolled")
        for mode,want in (("missing",b"missing dependency: depbase"),
                          ("conflict",b"dependency version conflict: depbase"),
                          ("cycle",b"dependency cycle: depmath"),
                          ("interrupted",b"HTTPS or response rejected")):
            install(g,mode,want)
            cmd(g,"dep-app",b"Unknown command: dep-app")
            listing=cmd(g,"ls -a /packages",b"  ..  (directory)")
            assert [x for x in listing.splitlines() if x.startswith(b"  ")]==[
                b"  .  (directory)",b"  ..  (directory)"],listing
        assert any(m=="interrupted" and path=="/repo/depbase-1.0.pkg" for m,path in server.requests)
        print("PASS missing dependency, version conflict, cycle and interrupted transitive transfer leave no app files",flush=True)
        install(g,"good",b"installed app dep-app 1.0 with 2 verified libraries")
        cmd(g,"dep-app",b"DEPENDENCY-APP PASS")
        cmd(g,"run /pkg.elf list",b"1 verified package(s)")
        cmd(g,"run /pkg.elf info dep-app",b"installed app dep-app 1.0")
        shutdown(g)
    with (a.out/"boot-2.log").open("wb") as log, guest(log) as g:
        ready(g)
        cmd(g,"dep-app",b"DEPENDENCY-APP PASS")
        cmd(g,"run /pkg.elf remove depbase",b"dependency depbase is required by dep-app")
        cmd(g,"run /pkg.elf remove depmath",b"dependency depmath is required by dep-app")
        cmd(g,"run /pkg.elf remove dep-app",b"removed app dep-app")
        cmd(g,"dep-app",b"Unknown command: dep-app")
        cmd(g,"run /pkg.elf list",b"0 verified package(s)")
        shutdown(g)
    print(f"PASS native dependency install and reverse removal on {a.cpus} CPUs / {a.disk_mib} MiB disk",flush=True)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    for arg in ("pkg","example","out"): p.add_argument("--"+arg,type=Path,required=True)
    p.add_argument("--crash",action="store_true",help="use only a test-hook package executable")
    p.add_argument("--cpus",type=int,choices=(1,16),default=16)
    p.add_argument("--disk-mib",type=int,choices=(128,2048),default=128)
    a=p.parse_args()
    a.pkg,a.example,a.out=(v.resolve() for v in (a.pkg,a.example,a.out))
    a.out.mkdir()
    os.chdir(Path(__file__).resolve().parent.parent)
    with TemporaryDirectory(dir=a.out,prefix="fixture-keys-") as folder:
        root=Path(folder)
        data=create_credentials(root)
        cfg,ca,key=data[6:]
        work=Path("build").resolve()
        files={"pkg.elf":a.pkg.read_bytes(),"pkg-repo.conf":cfg,"repo-ca.der":ca,"publisher.der":key}
        build_boot_sfs(work,a.out/"fixture.sfs",files,total_blocks=8192)
        iso=a.out/"fixture.iso"
        build(work/"kernel.elf",a.out/"fixture.sfs",iso,Path("boot/grub.cfg").resolve(),uefi_kernel=work/"kernel-uefi.elf")
        with Fixture(data) as server:
            server.RequestHandlerClass=Dependencies
            server.mode="missing"
            server.repos=fixtures(root,a.example)
            worker=Thread(target=server.serve_forever,daemon=True); worker.start()
            try: run(a,iso,server,sha256(cfg).hexdigest())
            finally: server.shutdown()
if __name__=="__main__":
    main()
