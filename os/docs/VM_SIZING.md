# Variable-capacity UEFI VM installation

The UEFI VM installer accepts blank **48 MiB through 32 GiB** disks with
512-byte logical sectors. Starting with 0.2.0-rc.2, the installed SFS root
spans all usable GPT sectors after the EFI partition. GPT, the 40 MiB EFI
system partition, the allocation maps, inode table and journal take space
and are not file capacity. `df` reports SFS data capacity and actual free
space in KiB. Older candidates with a fixed SFS budget are not automatically
resized. The legacy BIOS installer uses its separate fixed-size path.

The installer verifies every sector is blank before writing. This can take
substantial time on a large virtual disk. It refuses any nonzero data
without changing the target and does not attempt to install to a physical
drive. Use a disposable blank virtual disk, not an existing Boxes disk.
A disk beyond the supported size or with different logical sectors is
refused; there is no unlimited-capacity or bare-metal claim.

For larger roots, the installer expands both the allocation bitmap and the
inode table, and relocates seed file blocks and their pointer tables.
This raises the large-volume inode budget to 4,096. SFS v1 files have an approximately 8 MiB limit; fresh SFS v2 files
use a third indirect level. Existing v1 disks are not converted. Full-disk use refers to aggregate SFS
data capacity, not a single file or a guarantee of unlimited file count.

The GRUB boot kernel now maps up to the first **1 GiB** of physical RAM and
uses the usable RAM reported within that range. It can start with different
guest RAM settings, but it cannot use all memory on a larger guest yet.
The ISO installer includes a 64 MiB payload; start with at least **192 MiB**
of VM RAM for the supported test configuration. The separate signed native
EFI loader still provides a first-512-MiB memory map.

```sh
make -C os iso
python3 -B os/tools/test_sized_install.py --logs /tmp/opertur-geometry
```

The test checks the installer at the lower boundary, several intermediate
and odd-sector counts, and nonblank-media refusal. It verifies both GPT
and SFS geometry, then repositions one real test file on the last SFS
data sector of each powered-off disposable disk. OPERtur appends to the
file at that address, then cold-boots without the ISO and checks the bytes.
It does not write every sector or assert support beyond the tested range.

The upper-bound runs are intentionally opt-in because of the full scan:

```sh
python3 -B os/tools/test_sized_install.py --case maximum-nvme \
  --case maximum-ide --logs /tmp/opertur-max-boundary
```

## Storage capacity regression

A large partition does not remove the SFS v1 per-file limit of 16,524
sectors (8 MiB plus 70 KiB). On new SFS v2 volumes the triple-indirect
tree raises the addressable ceiling to 2,113,676 sectors (just over 1 GiB).
Guest I/O has been verified at 64 MiB, not at the theoretical ceiling. This installer
change applies to new VM installations; it does not resize existing roots.

```sh
make -C os iso build/sfs-capacity-c.elf
python3 -B os/tools/test_storage_capacity.py --logs /tmp/opertur-storage-test
```

The test builds a separate ISO containing a test-only guest program, not
shipped on the normal ISO. It writes and checks 272 MiB of nonzero patterned
file data, then checks the same bytes on a second boot with the ISO removed.
A 48 MiB disk separately exercises ENOSPC, verifies an existing file and EOF,
and confirms a freed block can be reused after reboot.

The full in-guest 272 MiB write is a soak test: SFS journals individual
512-byte sectors, so it can be slow, especially under TCG. To check high
addresses faster, add `--seeded-bulk`: the runner provisions 264 MiB of
fixture data offline, then writes 2 MiB from the installed guest. It checks
the guest-created file's physical allocation and re-verifies its contents
after shutdown and cold boot without the ISO. Run `--disk ide` to test
the IDE path or `--installed-accel kvm` to accelerate disk-only boots.

## 16-vCPU base-system profile

Run the exact ISO with a fresh disposable virtual disk:

```sh
python3 -B os/tools/test_qemu_install_profile.py \
    --iso /path/to/opertur-network.iso \
    --logs /path/to/new-acceptance-log-directory
```

By default this installs and boots on QEMU q35, UEFI, multithreaded TCG,
16 configured vCPUs, 1024 MiB RAM and a 2048 MiB NVMe disk. It requires all
secondary CPUs to finish kernel initialization, runs guest programs, and
checks a real file across cold boots without the ISO. No public network,
physical machine, or CPU scaling claim follows from this profile.

A stalled read on a responsive QEMU TCG NVMe controller can recover via
one bounded controller reset, ring reinitialization and retry of the same
read. The old DMA queues are not reused before the controller is disabled.
A write with an unconfirmed outcome is never retried by this path and the
installer fails closed on that error. The serial logs retain timeouts and
recoveries for inspection; success does not imply the emulator never stalled.
