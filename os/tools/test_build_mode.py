#!/usr/bin/env python3
"""Verify cache validity across build mode and feature flag changes."""
import argparse
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


def test(out):
    with TemporaryDirectory(prefix="mode-objects-",dir=out) as work:
        root=Path(work)
        obj=root/"kernel/tcp.o"
        stamp=root/".compile-config"

        def run(mode,test,target=obj):
            return subprocess.check_output(["make","-j2",f"BUILD_DIR={root}",f"BUILD={mode}",
                                          f"ENABLE_NET_TEST={test}",str(target)],text=True)

        assert "-O2 -g" in run("debug",0)
        before=obj.stat().st_mtime_ns,stamp.stat().st_mtime_ns
        assert " -c " not in run("debug",0)
        assert before==(obj.stat().st_mtime_ns,stamp.stat().st_mtime_ns)
        assert "-DNET_SELF_TEST" in run("debug",1)
        assert before[0]!=obj.stat().st_mtime_ns
        release=run("release",0)
        assert "-Os -DNDEBUG" in release and "-DNET_SELF_TEST" not in release
        digest=obj.read_bytes()
        before=obj.stat().st_mtime_ns,stamp.stat().st_mtime_ns
        assert " -c " not in run("release",0)
        assert before==(obj.stat().st_mtime_ns,stamp.stat().st_mtime_ns)
        assert obj.read_bytes()==digest
        assert "-O2 -g" in run("debug",0)
        assert obj.read_bytes()!=digest
        exe=root/"service-log-fixture-c.elf"
        assert " -c " in run("release",0,exe)
        assert (root/"boot/service-log-fixture-c.o").is_file()
        assert " -c " not in run("release",0,exe)
    print("PASS build mode and feature transitions, identical-mode no-op",flush=True)


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("out",type=Path,help="existing directory for disposable test objects")
    test(p.parse_args().out.resolve())
