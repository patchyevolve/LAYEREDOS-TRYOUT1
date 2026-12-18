#!/usr/bin/env python3
"""Check the exact signed installer in disposable QEMU guests, never Fedora."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess

from mk_secure_diag_iso import package
from test_service_log_rotation import OVMF, SECURE, VM
from test_sized_install import MARKER, move_marker_to_last_data_sector, verify_layout

MIB=1024**2
GIB=1024**3
REJECT=b"Access Denied"
PROMPT=b"USER> "
RECOVERY=b"OS> "
BOOT_ID=Path("/proc/sys/kernel/random/boot_id")

def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f,"sha256").hexdigest()

def exact_command(g,line,prompt,want,timeout=90):
    g.send(line+b"\r")
    seen=g.wait_for(prompt,timeout)
    assert want in seen,(line,seen[-3000:])
    return seen

def boot_check(g,revision,cpus):
    early=g.wait_for(SECURE,135)
    assert b"Security Violation" not in early
    boot=g.wait_for(PROMPT,150)
    assert b"[BOOT] Source revision: "+revision in boot,boot[-1500:]
    assert b"INIT: ready as PID 1" in boot,boot[-1500:]
    if cpus>1:
        assert f"[SMP] {cpus-1}/{cpus-1} AP(s) online".encode() in boot
    detected=re.search(rb"\[BOOT\] Detected memory: (\d+) MB",boot)
    assert detected and 960<=int(detected[1])<=1024,detected
    out=exact_command(g,b"version",PROMPT,revision)
    assert b"-dirty" not in out
    exact_command(g,b"run /hello-dyn.elf",PROMPT,b"hello-dyn ALL TESTS PASSED")
    return int(detected[1])

def main():
    arg=argparse.ArgumentParser(description=__doc__)
    for key in ("iso","vars","signed-installer","out"):
        arg.add_argument("--"+key,type=Path,required=True)
    arg.add_argument("--revision",required=True)
    args=arg.parse_args()
    if not re.fullmatch(r"[0-9a-f]{40}",args.revision): arg.error("full clean SHA required")
    rev=args.revision.encode("ascii")
    out=args.out.resolve()
    out.mkdir()
    iso=args.iso.resolve()
    host_before=BOOT_ID.read_text()
    baseline=digest(iso)
    tampered=out/"tampered-test-only.efi"
    payload=bytearray(args.signed_installer.read_bytes())
    assert len(payload)>128*1024
    payload[len(payload)//2]^=1
    tampered.write_bytes(payload)
    tampered_iso=out/"tampered-test-only.iso"
    package(tampered,tampered_iso,installer=True)

    def blank(name,size=2*GIB):
        disk=out/(name+".raw")
        with disk.open("xb") as f: f.truncate(size)
        return disk

    def guest(log,name,disk,cpus,media=None,trust=args.vars):
        vars_file=out/(name+".json")
        shutil.copyfile(trust,vars_file)
        return VM(log,disk,vars_file,cpus,media)

    def reject(name,media,trust):
        disk=blank(name)
        with (out/(name+".log")).open("xb") as log,guest(log,name,disk,1,media,trust) as g:
            g.wait_for(REJECT,90)
        assert SECURE not in (out/(name+".log")).read_bytes()
        assert disk.stat().st_blocks==0
        print("PASS",name,"firmware rejected media without modifying disk",flush=True)

    reject("untrusted-signer",iso,OVMF/"vars.secboot.json")
    reject("tampered-signed-installer",tampered_iso,args.vars)
    results=[]
    for cpu,disk_mib in ((1,2048),(16,2048),(16,4096)):
        profile=f"{cpu}cpu-{disk_mib}mib"
        disk=blank(f"blank-{profile}",disk_mib*MIB)
        name=f"install-{profile}"
        with (out/(name+".log")).open("xb") as log,guest(log,name,disk,cpu,iso) as g:
            g.wait_for(SECURE,180)
            msg=g.wait_for(b"Type exactly INSTALL UEFI nvme0",150)
            assert rev in msg and b"-dirty" not in msg
            g.send(b"INSTALL UEFI nvme0\r")
            g.wait_for(b"Installation complete. Power off, remove the ISO",400)
        assert disk.stat().st_size==disk_mib*MIB and disk.stat().st_blocks>0
        subprocess.run(["sfdisk","--verify",str(disk)],check=True)
        parts=json.loads(subprocess.check_output(["sfdisk","--json",str(disk)]))["partitiontable"]["partitions"]
        base,superblock=verify_layout(disk,disk_mib*MIB//512,parts[1])
        expected_root=(superblock[2]-superblock[6])//2
        high_lba=None
        rounds=[]
        for boot in (1,2):
            name=f"installed-{profile}-cold-{boot}"
            with (out/(name+".log")).open("xb") as log,guest(log,name,disk,cpu) as g:
                memory=boot_check(g,rev,cpu)
                g.send(b"recovery\r")
                g.wait_for(b"Recovery console restored.",60)
                g.wait_for(RECOVERY,60)
                df=exact_command(g,b"df",RECOVERY,b"nvme0p2")
                mounted=re.search(rb"nvme0p2\s+(\d+)\s+\d+\s+(\d+)\s+(\d+)%\s+/",df)
                assert mounted and int(mounted[1])==expected_root and int(mounted[2])>expected_root-65536,df
                if boot==1:
                    exact_command(g,b"writefile /stage8-release-proof stage8-persistent",RECOVERY,b"writefile: ok")
                    exact_command(g,b'writefile /etc/init.conf "release-proof /hello-dyn.elf - 0"',
                                  RECOVERY,b"writefile: ok")
                    if disk_mib>2048:
                        exact_command(g,b"writefile /sized-check "+MARKER,RECOVERY,b"writefile: ok")
                else:
                    exact_command(g,b"cat /stage8-release-proof",RECOVERY,b"stage8-persistent")
                    # This application is launched by the actual installed
                    # /etc/init.conf, not merely the ramdisk fallback seed.
                    for _ in range(12):
                        g.send(b"cat /services.log\r")
                        if b"hello-dyn ALL TESTS PASSED" in g.wait_for(RECOVERY,60):
                            break
                    else:
                        raise AssertionError("persistent service did not run from /etc/init.conf")
                    if disk_mib>2048:
                        exact_command(g,b"cat /sized-check",RECOVERY,MARKER)
                g.send(b"poweroff\r")
                g.wait_for(b"INIT: power event mode=1",55)
                g.wait_for(b"[POWER] Block cache synced",50)
                g.wait_for(b"System poweroff.",60)
                assert g.process.wait(15)==0
            if disk_mib>2048 and boot==1:
                high_lba=move_marker_to_last_data_sector(disk,base,superblock)
            trace=(out/(name+".log")).read_bytes()
            assert b"KERNEL PANIC" not in trace and b"PAGE FAULT" not in trace
            if boot==2:
                assert b"SERVICED: starting release-proof attempt 1" in trace
            rounds.append({"cold_boot":boot,"detected_memory_mib":memory,"root_kib":int(mounted[1])})
        results.append({"vcpus":cpu,"memory_config_mib":1024,"disk_bytes":disk.stat().st_size,
                        "high_data_sector_checked":high_lba,"boots":rounds})
        print(f"PASS {profile}: fresh signed install, two cold boots, dynamic ELF, persistent file, orderly power",flush=True)
    assert BOOT_ID.read_text()==host_before
    assert digest(iso)==baseline
    (out/"installed-release.json").write_text(json.dumps(
        {"source":args.revision,"iso_sha256":baseline,"firmware":"QEMU OVMF Secure Boot",
         "profile_results":results,"rejected_untrusted":True,"rejected_tamper":True},indent=2)+"\n")

if __name__=="__main__":
    main()
