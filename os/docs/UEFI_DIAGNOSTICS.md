# UEFI live diagnostics

Build with `make -C os iso-diag`. The result is `os/opertur-uefi-diag.iso`.
It boots only through x86-64 UEFI and contains no installer menu or disk
image to copy. Its kernel accepts only its two diagnostic boot modes and
does not initialize ATA, AHCI, or NVMe. The shell and its files are in RAM.

## What to look for

- **See the GRUB menu, but no OPERtur header:** a failure may have happened
  before the framebuffer was mapped, or firmware supplied a mode the kernel
  does not support. The kernel retains COM1 logging if available.
- **See the header, but boot stops:** photograph the pinned **Last
  checkpoint** and the last lines beneath it. That checkpoint is the most
  recent boot step *entered*, not a claim it finished.
- **See a red panic banner:** the diagnostic kernel halts instead of
  rebooting. Photograph the reason and the pinned exception vector, RIP
  (instruction address), error code, and CR2 (faulting address, for page
  faults). Those values, plus the matching build, help locate the failure.
- **See `OS>`:** try `version` and then `help`. The VM verification uses
  the emulated PS/2 keyboard. Laptop keyboards may use a different interface.

The second boot entry deliberately causes a kernel-mode page fault so you
can see how a real fault looks. It does not write to disks. The normal live
entry is the default.

## Verification or first laptop test

```sh
make -C os iso-diag
python3 -B os/tools/test_uefi_diag.py --logs /tmp/opertur-uefi-diag
```

The QEMU test checks text in the actual screen pixels, presses physical
keys through the VM's keyboard, verifies that the intentional panic screen
stays in place, and compares an attached disposable disk before and after.
System-disk write access is not exercised.

On physical hardware, use a **spare USB stick** and the one-time UEFI boot
menu; do not overwrite the internal SSD or change the permanent boot order.
The ISO is not Secure Boot-signed. If the firmware blocks it, stop there
rather than changing security settings blindly. No ThinkBook boot or
keyboard compatibility is claimed until tested on the laptop.

The diagnostic bitmap font is distributed under
[SIL OFL 1.1](licenses/DiagConsole-Font-OFL.txt).

For the separate firmware-trusted signed image, see
[Secure Boot diagnostics](UEFI_SECURE_BOOT.md).
