"""Exercise the release command on the exact installed ISO, provisioning only on scratch disk."""
from base64 import b64encode
from pathlib import Path
from threading import Thread
from test_bios_iso import Guest
import os, re, shutil, socket, ssl, subprocess, sys, tempfile

iso, logs, roots = map(lambda s: Path(s).resolve(), sys.argv[1:4])
cpus = int(sys.argv[4])
logs.mkdir(parents=True, exist_ok=True)
ovmf = Path("/usr/share/edk2/ovmf")
with tempfile.TemporaryDirectory(prefix="opertur-release-https-") as td:
    p = Path(td)
    disk, var, wrapper = p/"nvme.raw", p/"vars.fd", p/"qemu-tls"
    with disk.open("wb") as f:
        f.truncate(256*1024**2)
    def guest(log, media=None, exe="/usr/bin/qemu-system-x86_64"):
        shutil.copyfile(ovmf/"OVMF_VARS.fd", var)
        return Guest(log, exe, disk, media, nvme=True, nvme_serial="opertur-install",
                     memory=512, firmware=(ovmf/"OVMF_CODE.fd",var),
                     stay_on_shutdown=False)
    with (logs/"install.log").open("wb") as log, guest(log, iso) as vm:
        vm.wait_for(b"The highlighted entry", 90)
        vm.send(b"n")
        vm.wait_for(b"Type exactly INSTALL UEFI nvme0", 120)
        vm.send(b"INSTALL UEFI nvme0\r")
        vm.wait_for(b"Installation complete. Power off, remove the ISO", 280)
    for mode in ("trusted","wrong-hostname","untrusted-root","expired","no-entropy","invalid-time"):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = ssl.TLSVersion.TLSv1_3
        kind = "expired" if mode == "expired" else "valid"
        ctx.load_cert_chain(str(roots/f"{kind}.pem"), str(roots/f"{kind}.key"))
        with socket.create_server(("127.0.0.1", 0)) as server:
            server.settimeout(150); seen=[]
            def serve():
                try:
                    sock, _ = server.accept()
                    with sock:
                        sock.settimeout(150)
                        with ctx.wrap_socket(sock, server_side=True) as tls:
                            request = tls.recv(4096)
                            if request:
                                seen.append(request)
                                tls.sendall(b"HTTP/1.0 200 OK\r\nContent-Length: 13\r\n\r\n")
                                tls.sendall(b"verified-body")
                except (OSError, TimeoutError) as e:
                    print(f"{mode} host TLS: {type(e).__name__}: {e}", flush=True)
            thread = Thread(target=serve, daemon=True)
            thread.start()
            port = server.getsockname()[1]
            cpu_model = "qemu64,-rdrand" if mode == "no-entropy" else "qemu64,+rdrand"
            rtc = "base=1999-01-01T00:00:00,clock=vm" if mode == "invalid-time" else "base=utc,clock=host"
            wrapper.write_text(f'#!/bin/sh\nexec /usr/bin/qemu-system-x86_64 "$@" -smp {cpus} -cpu {cpu_model} -rtc {rtc} -netdev user,id=test,restrict=on,guestfwd=tcp:10.0.2.100:8443-tcp:127.0.0.1:{port} -device e1000,netdev=test\n')
            wrapper.chmod(0o700)
            anchor = roots/("other-test-root.pem" if mode=="untrusted-root" else "trusted-test-root.pem")
            der = subprocess.check_output(["openssl","x509","-in",str(anchor),"-outform","DER"])
            ca = "b64:" + b64encode(der).decode()
            provision = f'writefile /qa-local-ca "{ca}"'
            assert len(provision) < 500
            hostname = "wrong.fixture.test" if mode=="wrong-hostname" else "oper.fixture.test"
            with (logs/f"{mode}.log").open("wb") as log, guest(log, exe=str(wrapper)) as vm:
                vm.wait_for(b"[DHCP] Configuration complete", 120)
                vm.wait_for(b"OS> ", 150)
                vm.shell(provision, b"writefile: ok")
                vm.send(f"run /https-get.elf -p 8443 --peer4 10.0.2.100 {hostname} /fixture /qa-local-ca\r".encode())
                out = vm.wait_for(b"OS> ", 80)
                if mode == "trusted":
                    assert b"HTTP/1.0 200 OK" in out and b"verified-body" in out and b"PAGE FAULT" not in out, out[-2500:]
                else:
                    match = re.search(br"HTTPS failed: error=-\d+ certificate_flags=(?:0x)?([0-9a-fA-F]+)", out)
                    assert match, out[-2500:]
                    flags = int(match[1],16)
                    if mode in ("no-entropy", "invalid-time"):
                        assert flags in (0, 0xffffffff), out[-2500:]
                    else:
                        assert flags not in (0, 0xffffffff), out[-2500:]
                vm.send(b"poweroff\r")
                vm.wait_for(b"System poweroff.", 30)
                assert vm.process.wait(timeout=20)==0
            thread.join(5)
            assert len(seen)==(1 if mode=="trusted" else 0),(mode, seen)
        print(f"PASS exact ISO guest HTTPS {mode}, {cpus} vCPU(s)", flush=True)
