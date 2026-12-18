# VM foundation before DOOM

Use a fresh QEMU/UEFI NVMe VM with a sparse 8 GiB disk and 512 MiB RAM.
Start with one vCPU for repeatable diagnostics; re-test with two vCPUs
once networking, process cleanup, and timers pass together. These are
engineering targets, not measured minimums. Do not modify the existing
GNOME Boxes VM. The optional 32 GiB capacity sweep is not a release gate
for this profile.

| Gate | What must work in a fresh installed VM |
|---|---|
| Storage | List, create, read, rename, truncate and unlink files; keep a single 64 MiB patterned file across a cold boot; verify the bytes and space reclamation. Verify that a full disk preserves old data and reports an error. |
| Processes | Launch independent native ELF programs, run them repeatedly, and reap normal and failed exits without leaking resources or breaking the shell. |
| Networking | Fetch a known blob from a controlled HTTP fixture and verify its checksum. Add DNS and certificate-verified HTTPS as separate gates before claiming public-web support. |
| Graphics and input | Run a native pixel test with stable pacing and responsive press/release events in the VM window, then return to the shell. |
| Audio | Play a known PCM test through the selected virtual audio device, without starving input or drawing. |
| Installation | Fetch, verify, install, and launch a native package on an installed disk; confirm it and its settings survive reboot. Keep a simple browser page separate from the downloader and package test. |

A published ISO must pass the selected suite on its exact packaged bytes.
Do not mark these gates verified based on a different ISO or boot mode.

## SFS work

SFS v2 enables triple-indirect addressing on fresh images. Its distinct
magic keeps older kernels from treating those images as v1. Existing v1
volumes still mount without conversion and retain the 8 MiB + 70 KiB cap.
The two limits are properties of the mounted volume, not its disk capacity.

The engineering build was verified on disposable QEMU UEFI NVMe disks:
one guest wrote and byte-compared a real 64 MiB file before and after a
cold boot, then truncated/unlinked it and reclaimed the space; a second
returned ENOSPC and preserved earlier data. A copied v1 volume retained
its existing data and magic and stayed writable across reboot. The
non-fixture ISO also passed 18 native process launches over two cold
boots. These results do not qualify an older packaged ISO for SFS v2,
and interruption recovery remains a separate gate.

```sh
make -C os iso build/sfs-large-c.elf
python3 -B os/tools/test_mksfs.py
python3 -B os/tools/test_sfs_large.py --logs /tmp/opertur-large
python3 -B os/tools/test_installed_processes.py --iso os/opertur.iso --logs /tmp/opertur-process
```

DOOM is the final integration exercise, not a prerequisite for these tests.
Record the demo from the host; no guest video encoder is required.
