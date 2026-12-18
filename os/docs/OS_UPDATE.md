# Signed boot updates and automatic rollback (QEMU)

This is a VM-only update path for fresh installations made from the A/B
Secure Boot ISO. It does not convert an old installation, change the laptop
firmware, or replace the stable installer kit. The update stages a new EFI
kernel image alongside the old image; the root filesystem, installed apps,
profiles, and files remain on the same partition. There is no userland
migration, installed root integrity coverage, key revocation policy beyond
firmware, or OS version anti-rollback in this limited update format.

1. Shut down the A/B VM. Verify that the kit's signing certificate came
   from the kit, not with the downloaded update.
2. From the kit folder, run:

       python3 os_update.py --certificate VM-CERT.pem --signature os-update.sig os-update.efi

   The tool verifies the detached signature, refuses physical disks and
   unknown layouts, and uses the same lock as the QEMU launcher. It writes
   only to the inactive slot, syncs and verifies the image, then writes a
   redundant state record to arm one trial.
3. Start the VM with bash launch.sh boot. A valid candidate runs once under
   UEFI Secure Boot. Only native PID 1 can confirm it, after the intended
   persistent NVMe root mounts and init reaches its readiness call. Check
   version in the guest, then poweroff and cold-boot again.

The firmware authenticates the selector and the selected slot independently.
If a trial is rejected before handoff, the old image boots immediately. If
the trial panics or hangs before confirming, the next power cycle starts the
old image automatically, without an interactive boot choice. A fully hung
guest still needs a power cycle; this change does not add a watchdog upstream
of the kernel. The kit uses QEMU write-through storage; no claim is made
about arbitrary host/controller caches or power-loss atomicity of physical
media. No in-guest update download or staging is included in this milestone.

## Layout and durability
The EFI system partition remains 40 MiB. Its six-MiB FAT volume is an
immutable firmware-visible filesystem with a signed selector; reserved raw
regions after the FAT volume contain two checksummed state sectors and two
16 MiB image slots. The old image and the selector are not modified during
staging. The state journal alternates sectors spaced 4 KiB apart. Firmware
durably consumes the attempt before loading the candidate; a failure to write
the attempt does not run the candidate. Replacing the existing release's
launcher or OS update tools cannot add this layout to its old VM disk.
