# OPERtur VM ISO releases

Use a versioned release candidate when testing or sharing an ISO. Earlier
images such as `opertur-uefi-1g.iso` are development snapshots, not release
candidates. Do not overwrite or rename those snapshots.

The version comes from `os/src/include/opertur_version.h` and appears in
the shell, system interfaces, seed filesystem and ISO manifest. Increment
`-rc.N` for a new candidate. Build from a committed revision:

```sh
python3 os/tools/package_iso.py --ref HEAD
cd os/releases/opertur-try1-0.2.0-rc.2-x86_64-vm
sha256sum -c SHA256SUMS
```

The package contains an unsigned x86-64 BIOS/UEFI VM ISO, the exact source
commit in `OPERTUR-RELEASE.json` (also embedded at the ISO root), and a
SHA-256 checksum. The packager never builds from uncommitted local files.
`make -C os iso` still produces the unversioned developer ISO.

## Verification before declaring a path ready

From the checkout root, run the smoke gates on the packaged artifact:

```sh
python3 -B os/tools/test_iso_candidate.py \
  os/releases/opertur-try1-0.2.0-rc.2-x86_64-vm --logs /tmp/opertur-rc1-check
```

Use `--mode bios`, `--mode uefi-ide` or `--mode uefi-nvme` to run only
one path. The test uses fresh VM disk files, not an existing VM or host disk.

Track results against the exact ISO checksum, and mark each path separately.
A release-candidate label is not a test pass.

- BIOS and UEFI IDE: boot the ISO; install to a new blank virtual disk;
  boot again with the ISO removed; verify a new file survives shutdown.
- UEFI NVMe: additionally verify target refusal and sustained writes and
  readback across shutdown/reboot. Keep this path experimental until those
  pass. A clean short smoke test alone does not clear a bulk timeout.
- Check `version` and `cat /version.txt` agree. With a sufficiently large
  target, verify SFS spans the remaining GPT space and `df` reports usable
  file capacity after metadata, not the full physical disk size. Use the
  whole-disk geometry/last-sector checks in `VM_SIZING.md`.
- This installer is unsigned and VM-scoped. The signed diagnostics ISO is a
  separate artifact, not a Secure Boot installer. Do not infer bare-metal
  support or modify the host's Secure Boot settings for these tests.
