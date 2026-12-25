#!/usr/bin/env python3
"""Build, install and verify one disposable OPERtur UEFI + NUMA guest."""

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import select
import shutil
import stat
import subprocess
import sys
import tempfile
from contextlib import contextmanager
from threading import Thread
import time

from test_bios_iso import Guest
from test_pkg_repo import Fixture, create_credentials
from test_pkg_system_install import make_pkg
from test_secure_diag import store_with_test_certificate

OS = Path(__file__).resolve().parents[1]
OVMF = Path("/usr/share/edk2/ovmf")
FIRMWARE = "OVMF.qemuvars.fd"
BOOT_ID = Path("/proc/sys/kernel/random/boot_id")
HOST, PAGE = "www.rfc-editor.org", "/rfc/rfc9112.txt"
SECURE = b"[BOOT] Loader: native UEFI (Secure Boot enforced by loader)"
USER, RECOVERY = b"USER> ", b"OS> "
DISK_BYTES = 2 * 1024**3


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def path_arg(path):
    require(not any(x in str(path) for x in (",", "\r", "\n")),
            f"QEMU cannot use this path: {path}")
    return str(path)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def private_file(path):
    s = path.lstat()
    require(stat.S_ISREG(s.st_mode) and s.st_nlink == 1 and s.st_uid == os.getuid(),
            f"Not a private regular file: {path}")
    return s


def git(*args):
    return subprocess.check_output(["git", "-C", str(OS.parent), *args], text=True).strip()


def qemu_args(qemu, firmware, work, accel, media=None, repository_port=None):
    wan = "user,id=wan,ipv6=off,restrict=off"
    if repository_port is not None:
        require(media is None and type(repository_port) is int and 1 <= repository_port <= 65535,
                "A disposable repository requires a valid loopback port on an installed guest")
        wan += f",guestfwd=tcp:10.0.2.100:8443-cmd:nc 127.0.0.1 {repository_port}"
    drive = path_arg(work / "disk.raw")
    variables = path_arg(work / "vars.json")
    return [
        qemu, "-accel", "kvm" if accel == "kvm" else "tcg,thread=multi",
        "-machine", "q35,smm=off", "-cpu", "host" if accel == "kvm" else "qemu64,+rdrand",
        "-smp", "4,sockets=2,cores=2,threads=1", "-m", "1024",
        "-object", "memory-backend-ram,id=ram0,size=512M",
        "-object", "memory-backend-ram,id=ram1,size=512M",
        "-numa", "node,nodeid=0,cpus=0-1,memdev=ram0",
        "-numa", "node,nodeid=1,cpus=2-3,memdev=ram1",
        "-numa", "dist,src=0,dst=1,val=24",
        "-display", "none", "-monitor", "none", "-serial", "stdio", "-no-reboot",
        "-bios", path_arg(firmware),
        "-device", f"uefi-vars-x64,jsonfile={variables},force-secure-boot=on",
        "-drive", f"file={drive},format=raw,cache=directsync,if=none,id=fullvm",
        "-device", "nvme,serial=opertur-install,mqes=7,drive=fullvm",
        ] + (["-boot", "d", "-cdrom", path_arg(media), "-nic", "none"] if media else
             ["-boot", "c", "-netdev", wan,
              "-device", "e1000,netdev=wan"])


def room():
    text = Path("/proc/meminfo").read_text()
    match = re.search(r"^MemAvailable:\s+(\d+)", text, re.M)
    require(match and int(match[1]) >= 6 * 1024**2, "Need at least 6 GiB available on the host")
    for entry in Path("/proc").glob("[0-9]*/comm"):
        try:
            require(not entry.read_text().startswith("qemu-system-"), "Another QEMU VM is already running")
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue


class FullGuest(Guest):
    def __init__(self, log, argv, disk):
        room()
        self.log, self.pending = log, b""
        self.exe = Path(argv[0]).resolve()
        self.drive = os.fsencode(f"file={disk},format=raw,cache=directsync,if=none,id=fullvm")
        self.process = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, bufsize=0)

    def __exit__(self, *args):
        try:
            super().__exit__(*args)
        finally:
            self.log.close()

    def wait_for(self, marker, timeout=40):
        return self.wait_for_any((marker,), timeout)[1]

    def wait_for_any(self, markers, timeout):
        deadline = time.monotonic() + timeout
        while not any(marker in self.pending for marker in markers):
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([self.process.stdout], [], [], remaining)[0]:
                raise RuntimeError(f"Timed out waiting for {markers!r}: {self.pending[-1400:]!r}")
            chunk = os.read(self.process.stdout.fileno(), 65536)
            require(chunk, f"QEMU exited before {markers!r}: {self.pending[-1400:]!r}")
            self.log.write(chunk)
            self.log.flush()
            self.pending += chunk
            require(len(self.pending) <= 2 * 1024**2, "Excessive guest serial output")
        marker = min((m for m in markers if m in self.pending), key=self.pending.index)
        previous, self.pending = self.pending.split(marker, 1)
        return marker, previous

    def assert_owned(self):
        proc = Path("/proc") / str(self.process.pid)
        require((proc / "exe").resolve(strict=True) == self.exe and
                self.drive in (proc / "cmdline").read_bytes().split(b"\0"),
                "Refusing to send input outside this disposable QEMU process")
    def send(self, data):
        self.assert_owned()
        super().send(data)

    def cut(self):
        self.assert_owned()
        self.process.kill()
        self.process.wait(20)


def firmware_copy(work):
    private_file(work / "trusted.json")
    target = work / "vars.json"
    if target.exists() or target.is_symlink():
        private_file(target)
    fd, temp = tempfile.mkstemp(prefix=".vars-", dir=work)
    with os.fdopen(fd, "wb") as stream:
        stream.write((work / "trusted.json").read_bytes())
    os.replace(temp, target)


def result(guest, line, marker, prompt, timeout=90):
    guest.send(line + b"\r")
    output = guest.wait_for(prompt, timeout)
    require(marker in output, f"{line!r}: missing {marker!r}; {output[-1600:]!r}")
    return output


def topology(log):
    require(b"[ACPI] SRAT: 2 NUMA nodes" in log and
            b"[ACPI] SLIT: node 0: 10 24 node 1: 24 10" in log and
            b"[SMP] 3/3 AP(s) online" in log, "Missing SRAT, SLIT or four-vCPU evidence")
    cpu_nodes = {int(cpu): int(node) for cpu, node in
                 re.findall(rb"CPU (\d+) -> node (\d+)", log)}
    require(cpu_nodes == {0: 0, 1: 0, 2: 1, 3: 1}, f"Unexpected CPU mapping: {cpu_nodes}")
    sizes = [0, 0]
    for length, node in re.findall(rb"\[NUMA\]\s+region \d+: [^\r\n]*?len=(?:0x)+(\w+) node=([01])", log):
        sizes[int(node)] += int(length, 16)
    require(all(500 * 1024**2 <= n <= 512 * 1024**2 for n in sizes),
            f"Unexpected NUMA memory bytes: {sizes}")
    return sizes


def stage(name, work, qemu, firmware, accel, media=None, repository_port=None):
    firmware_copy(work)
    return FullGuest((work / (name + ".log")).open("xb"),
                     qemu_args(qemu, firmware, work, accel, media, repository_port), work / "disk.raw")


@contextmanager
def disposable_repository(work, enabled):
    if not enabled:
        yield None, None
        return
    with tempfile.TemporaryDirectory(prefix="fixture-", dir=work) as tmp:
        folder = Path(tmp)
        data = create_credentials(folder)
        for name, blob in zip(("pkg-repo.conf", "repo-ca.der", "publisher.der"), data[6:]):
            (folder / name).write_bytes(blob)
        server = Fixture(data)
        server.mode = "command"
        worker = Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            yield folder, server
        finally:
            server.shutdown()
            server.server_close()
            worker.join(5)


def build_and_verify(a, work, qemu, firmware):
    with disposable_repository(work, a.package_fixture) as (seed, server):
        qualify(a, work, qemu, firmware, seed, server)


def qualify(a, work, qemu, firmware, repo_seed, repo_server):
    initial_boot_id = BOOT_ID.read_text()
    revision = git("rev-parse", "--verify", "--end-of-options", a.ref + "^{commit}")
    committed = work / "source"
    committed.mkdir()
    # Only tracked source from the selected commit: never archive the dirty worktree.
    with (work / "source.tar").open("xb") as stream:
        subprocess.run(["git", "-C", str(OS.parent), "archive", revision, "os"], stdout=stream, check=True)
    subprocess.run(["tar", "-xf", str(work / "source.tar"), "-C", str(committed)], check=True)
    (work / "source.tar").unlink()
    key, cert = work / "vm.key", work / "vm.pem"
    seed = (a.ovmf / "vars.secboot.json").resolve(strict=True)
    print(f"Building signed network installer for {revision}. Output: {work}", flush=True)
    with (work / "build.log").open("xb") as log:
        try:
            subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-x509", "-nodes", "-sha256",
                            "-days", "7", "-subj", "/CN=OPERtur disposable full VM/",
                            "-keyout", str(key), "-out", str(cert)], stdout=log, stderr=log,
                           timeout=30, check=True)
            der = subprocess.check_output(["openssl", "x509", "-in", str(cert), "-outform", "der"])
            store_with_test_certificate(seed, der, work / "trusted.json")
            env = {"PATH": os.environ["PATH"], "HOME": str(work), "LC_ALL": "C",
                   "BUILD": "release", "OPERTUR_AB_LAYOUT": "1",
                   "OPERTUR_UEFI_CERT": str(cert), "OPERTUR_UEFI_KEY": str(key)}
            if a.owner_setup:
                env.update(OPERTUR_FIRST_BOOT_SETUP="1", OPERTUR_ENABLE_SUDO="1")
            if repo_seed is not None:
                env["OPERTUR_VM_TEST_REPO_SEED"] = str(repo_seed)
            subprocess.run(["bash", str(committed / "os/tools/build_network_iso.sh"), str(work / "image"),
                            revision, path_arg(a.mbedtls.resolve(strict=True)), path_arg(a.ca.resolve(strict=True))],
                           env=env, stdout=log, stderr=subprocess.STDOUT, timeout=600, check=True)
        finally:
            key.unlink(missing_ok=True)
    iso = work / "image" / f"opertur-secure-install-{revision}.iso"
    iso_hash = digest(iso)
    print("Signed ISO built. Installing to a new 2 GiB virtual NVMe.", flush=True)
    with (work / "disk.raw").open("xb") as disk:
        disk.truncate(DISK_BYTES)
    disk_id = private_file(work / "disk.raw").st_ino
    if a.mode == "prepare":
        report = dict(source=revision, signed_iso_sha256=iso_hash, firmware_sha256=digest(firmware),
                      accelerator=a.accel, disk_bytes=DISK_BYTES, disk_inode=disk_id)
        with (work / "prepared.json").open("x") as stream:
            json.dump(report, stream, indent=2)
            stream.write("\n")
        print(f"Prepared a blank VM and signed installer in {work}.", flush=True)
        return
    with stage("install", work, qemu, firmware, "tcg", iso) as guest:
        guest.wait_for(SECURE, 140)
        prompt, seen = guest.wait_for_any(
            (b"Type exactly INSTALL UEFI nvme0", b"Nothing written."), 150)
        require(prompt.startswith(b"Type exactly "), "The installer refused the virtual disk")
        require(revision.encode() in seen, "Installer booted another source revision")
        guest.send(b"INSTALL UEFI nvme0\r")
        guest.wait_for(b"Installation complete. Power off, remove the ISO", 400)
    require(private_file(work / "disk.raw").st_blocks > 0, "Installer did not populate the disk")
    if repo_server is not None:
        package = repo_seed / "sudo-demo.pkg"
        native_app = committed / "os/build/hello-dyn.elf"
        package.write_bytes(make_pkg("sudo-demo", "1.0",
              [("app", "/usr/bin/sudo-demo", native_app.read_bytes())]))
        subprocess.run([sys.executable, "-B", str(committed / "os/tools/make_pkg_repo.py"),
                        "--key", str(repo_seed / "publisher.key"), "--revision", "10",
                        "--expires", str(int(time.time()) + 3600), "--out", str(repo_seed / "out"),
                        str(package)], check=True)
        repo_server.command_repo = {"/repo/" + file.name: file.read_bytes()
                                    for file in (repo_seed / "out/repo").iterdir()}
    print("Booting the installed disk only; checking HTTPS and persistence.", flush=True)
    reference = subprocess.check_output(["curl", "--noproxy", "*", "--ipv4", "--http1.0", "--fail",
        "--silent", "--show-error", "--max-time", "25", "--max-filesize", "1048576",
        "--proto", "=https", "-H", "Accept-Encoding: identity", f"https://{HOST}{PAGE}"], timeout=30)
    require(0 < len(reference) <= 1048576, "Invalid host HTTPS reference")
    https_hash = hashlib.sha256(reference).hexdigest()
    token = secrets.token_hex(12).encode()
    if a.owner_setup:
        ram, passed = qualify_owner(a, work, qemu, firmware, revision, reference, token, repo_server)
    else:
        for index in (1, 2):
            name = f"cold-{index}"
            with stage(name, work, qemu, firmware, a.accel) as guest:
                guest.wait_for(SECURE, 150)
                boot = guest.wait_for(USER, 150)
                require(b"INIT: ready as PID 1" in boot and b"[BOOT] Source revision: " + revision.encode() in boot,
                        "Wrong source or no native init/USER> prompt")
                ram = topology(boot)
                result(guest, b"run /hello-dyn.elf", b"hello-dyn ALL TESTS PASSED", USER)
                result(guest, b"recovery", b"Recovery console restored.", RECOVERY)
                mounted = result(guest, b"df", b"nvme0p2", RECOVERY)
                require(re.search(rb"nvme0p2[^\r\n]*\s/\s*(?:\r|\n)", mounted), "NVMe not mounted at /")
                if index == 1:
                    response = f"HTTPS body SHA-256 {https_hash} ({len(reference)} bytes)".encode()
                    result(guest, f"run /https-get.elf --sha256 {HOST} {PAGE}".encode(), response, RECOVERY, 110)
                    result(guest, b"writefile /full-vm-proof " + token, b"writefile: ok", RECOVERY)
                else:
                    result(guest, b"cat /full-vm-proof", token, RECOVERY)
                guest.send(b"poweroff\r")
                guest.wait_for(b"INIT: power event mode=1", 60)
                guest.wait_for(b"[POWER] Block cache synced", 50)
                guest.wait_for(b"System poweroff.", 60)
                require(guest.process.wait(20) == 0, "Guest did not shut down cleanly")
            trace = (work / (name + ".log")).read_bytes()
            require(b"KERNEL PANIC" not in trace and b"PAGE FAULT" not in trace, "Guest fault")
        passed = ["signed install", "two disk-only cold boots", "two-node SRAT/SLIT",
                  "admin USER> dynamic ELF", "independent OS> recovery", "public IPv4 HTTPS",
                  "persistent marker", "clean guest shutdown"]
    require(private_file(work / "disk.raw").st_ino == disk_id, "Guest disk identity changed")
    require(BOOT_ID.read_text() == initial_boot_id, "Host boot identity changed")
    require(digest(iso) == iso_hash, "Installer changed while testing")
    report = dict(scope="Integrated VM smoke; not Stage 8 requalification", source=revision,
        signed_iso_sha256=iso_hash, firmware_sha256=digest(firmware), accelerator=a.accel,
        qemu=subprocess.check_output([qemu, "--version"], text=True).splitlines()[0],
        machine="q35", install_accelerator="tcg", vcpus=4, node_memory_bytes=ram, node_distance=[[10, 24], [24, 10]],
        disk_bytes=DISK_BYTES, disk_inode=disk_id, https=f"https://{HOST}{PAGE}", https_sha256=https_hash,
        package_fixture=repo_server is not None, passed=passed)
    with (work / "verified.json").open("x") as stream:
        json.dump(report, stream, indent=2)
        stream.write("\n")
    print(f"PASS integrated installed VM. Evidence: {work / 'verified.json'}", flush=True)
    print(f"Open a console later: {OS / 'run-full-vm.sh'} boot --work {work}", flush=True)


def qualify_owner(a, work, qemu, firmware, revision, reference, token, repo):
    port = repo.server_port if repo else None
    login = b"login: "
    start = b"Choose username: "
    prefix = b"[BOOT] Source revision: " + revision.encode()
    secret, abandoned = (secrets.token_hex(24).encode() for _ in range(2))

    def boot(guest, marker):
        secure = guest.wait_for(SECURE, 180)
        seen = secure + guest.wait_for(marker, 210)
        require(prefix in seen and b"INIT: ready as PID 1" in seen and b"nvme0p2" in seen,
                "Wrong revision or no installed native init")
        require(RECOVERY not in seen, "Privileged prompt appeared before owner login")
        return topology(seen)

    def enter(guest, name, value):
        guest.send(name + b"\r")
        guest.wait_for(b"Password: ", 40)
        guest.send(value + b"\r")

    # Interrupt before confirmation, after the first secret was collected.
    with stage("interrupted-setup", work, qemu, firmware, a.accel, repository_port=port) as guest:
        boot(guest, start)
        guest.send(b"abandoned\r")
        guest.wait_for(b"Choose passphrase: ", 40)
        guest.send(abandoned + b"\r")
        guest.wait_for(b"Confirm passphrase: ", 40)
        guest.cut()

    for index in (1, 2):
        print(f"Owner profile: cold boot {index}/2.", flush=True)
        with stage(f"cold-{index}", work, qemu, firmware, a.accel, repository_port=port) as guest:
            ram = boot(guest, start if index == 1 else login)
            if index == 1:
                # Empty input and EOF must not abandon first-boot setup.
                for value in (b"\r", b"\x04"):
                    guest.send(value)
                    guest.wait_for(b"No username entered; try again.", 40)
                    guest.wait_for(start, 40)
                # The IRQ path dispatches Ctrl+C to the protected login process,
                # which ignores it and continues the same pending terminal read.
                guest.send(b"\x03")
                guest.wait_for(b"^C", 40)
                guest.send(b"Owner\r")
                guest.wait_for(b"Use 1 to 31 lowercase letters", 40)
                guest.wait_for(start, 40)
                guest.send(b"owner\r")
                guest.wait_for(b"Choose passphrase: ", 40)
                guest.send(secret + b"\r")
                guest.wait_for(b"Confirm passphrase: ", 40)
                guest.send(secret + b"\r")
                guest.wait_for(b"Owner account saved.", 270)
                guest.wait_for(login, 45)
            enter(guest, b"owner", secret)
            guest.wait_for(USER, 270)
            result(guest, b"id", b"uid=1000 gid=1000 euid=1000 egid=1000", USER)
            result(guest, b"pwd", b"/home/owner", USER)
            result(guest, b"run /hello-dyn.elf", b"hello-dyn ALL TESTS PASSED", USER)
            if index == 1:
                print("Owner login passed; checking public HTTPS and package installation.", flush=True)
                url = f"run /https-get.elf --sha256 {HOST} {PAGE}".encode()
                expected = f"HTTPS body SHA-256 {hashlib.sha256(reference).hexdigest()} ({len(reference)} bytes)"
                result(guest, url, expected.encode(), USER, 160)
                result(guest, b"touch owner-proof-" + token, b"touch", USER)
                result(guest, b"sudo /bin/sh", b"Usage: sudo pkg install NAME", USER)
                result(guest, b"run /pkg.elf install sudo-demo", b"requires root", USER)
                if repo:
                    result(guest, b"sudo-demo", b"unknown command", USER)
                    guest.send(b"sudo pkg install sudo-demo\r")
                    guest.wait_for(b"Owner passphrase: ", 45)
                    guest.send(secret + b"\r")
                    done = guest.wait_for(USER, 315)
                    require(b"sudo: signed package installed" in done, done[-2200:])
            result(guest, b"ls", b"owner-proof-" + token, USER)
            if repo:
                result(guest, b"sudo-demo", b"hello-dyn ALL TESTS PASSED", USER)
            result(guest, b"id", b"uid=1000 gid=1000 euid=1000 egid=1000", USER)
            guest.send(b"exit\r")
            require(RECOVERY not in guest.wait_for(login, 80), "Logout exposed privileged recovery")
            guest.cut()
    for name in ("interrupted-setup", "cold-1", "cold-2"):
        trace = (work / (name + ".log")).read_bytes()
        require(secret not in trace and abandoned not in trace and b"KERNEL PANIC" not in trace,
                "Credential echo or guest panic")
    if repo:
        paths = {record[1] for record in repo.requests}
        require({"/repo/index", "/repo/index.sig", "/repo/sudo-demo-1.0.pkg"} <= paths,
                "Repository log does not show signed artifact retrieval")
    tests = ["signed install", "setup restarts after interrupted confirmation",
             "setup survives blank and EOF, ignored Ctrl+C, and invalid username", "owner login",
             "two-node SRAT/SLIT", "dynamic ELF as UID 1000", "public IPv4 HTTPS",
             "locked logout", "disk-only reboot and persistent home file"]
    if repo:
        tests += ["authenticated signed package install", "installed app persists and runs as UID 1000"]
    return ram, tests



def interactive(a, work, qemu, firmware):
    require(work.stat().st_mode & 0o077 == 0 and work.stat().st_uid == os.getuid(),
            "VM directory must be private to this user")
    manifest = work / "prepared.json"
    manual = manifest.is_file()
    if not manual:
        require(a.mode == "boot", "Interactive install needs a VM created by prepare")
        manifest = work / "verified.json"
    private_file(manifest)
    report = json.loads(manifest.read_text())
    disk = private_file(work / "disk.raw")
    require(disk.st_size == report["disk_bytes"] and disk.st_ino == report["disk_inode"],
            "Disk does not match this disposable run")
    require(report["accelerator"] == a.accel and digest(firmware) == report["firmware_sha256"],
            "Use the same accelerator and firmware as the prepared or verified run")
    require(sys.stdin.isatty(), "Interactive VM operation needs a terminal")
    media = None
    if a.mode == "install":
        require(disk.st_blocks == 0, "Refusing installer launch on a disk that is no longer blank")
        revision = report["source"]
        require(re.fullmatch(r"[0-9a-f]{40}", revision), "Invalid installer revision")
        media = work / "image" / f"opertur-secure-install-{revision}.iso"
        private_file(media)
        require(digest(media) == report["signed_iso_sha256"], "Installer checksum mismatch")
    elif manual:
        subprocess.run(["sfdisk", "--verify", str(work / "disk.raw")], check=True,
                       stdout=subprocess.DEVNULL)
    firmware_copy(work)
    argv = qemu_args(qemu, firmware, work, "tcg" if media else a.accel, media)
    argv[argv.index("-serial") + 1] = "chardev:console"
    print("Offline installer." if media else "Disk-only boot.", flush=True)
    subprocess.run(argv + ["-chardev", "stdio,id=console,mux=on,signal=off"], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("verify", "prepare", "install", "boot"), nargs="?", default="verify")
    parser.add_argument("--ref", default="HEAD",
                        help="committed source ref (default: HEAD)")
    parser.add_argument("--mbedtls", type=Path, help="pinned Mbed TLS archive")
    parser.add_argument("--ca", type=Path, help="pinned CA bundle")
    parser.add_argument("--work", type=Path, required=True, help="new private run directory; existing for boot")
    profile = parser.add_mutually_exclusive_group()
    profile.add_argument("--owner-setup", dest="owner_setup", action="store_true",
                         help="fresh-install owner profile (default)")
    profile.add_argument("--legacy-admin-console", dest="owner_setup", action="store_false",
                         help="select the older test profile explicitly")
    parser.set_defaults(owner_setup=True)
    parser.add_argument("--package-fixture", action="store_true",
                        help="verification only: enroll a disposable loopback package repository")
    parser.add_argument("--ovmf", type=Path, default=OVMF)
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="tcg")
    a = parser.parse_args()
    if a.mode in ("verify", "prepare") and not (a.mbedtls and a.ca):
        parser.error("verify and prepare require --mbedtls and --ca")
    if a.package_fixture and (a.mode != "verify" or not a.owner_setup or a.accel != "tcg"):
        parser.error("--package-fixture requires verify with the owner profile and TCG")
    qemu = shutil.which("qemu-system-x86_64")
    require(qemu, "qemu-system-x86_64 not found")
    firmware = (a.ovmf / FIRMWARE).resolve(strict=True)
    require(a.accel != "kvm" or os.access("/dev/kvm", os.R_OK | os.W_OK),
            "KVM unavailable; omit --accel or select tcg")
    work = a.work.absolute()
    require(not work.is_symlink(), "The run directory cannot be a symlink")
    work = work.resolve()
    path_arg(work)
    lock_dir = Path(os.environ.get("XDG_RUNTIME_DIR") or (Path.home() / ".cache"))
    lock_file = lock_dir / "opertur-full-vm.lock"
    os.umask(0o077)
    fd = os.open(lock_file, os.O_RDWR | os.O_NOFOLLOW | os.O_CREAT, 0o600)
    with os.fdopen(fd, "wb") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        room()
        if a.mode in ("verify", "prepare"):
            work.mkdir(mode=0o700)
            build_and_verify(a, work, qemu, firmware)
        else:
            interactive(a, work, qemu, firmware)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
        sys.exit(f"Full VM failed: {exc}. Check the run directory logs if created.")
