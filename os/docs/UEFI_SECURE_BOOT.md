# Secure Boot diagnostics: owner-trusted UEFI image

This is the signed installed-VM path. Use a disposable NVMe image with a private OVMF trust store. The GRUB development ISO and a stock firmware boot are different paths; see [image types](ISO_RELEASES.md).

This target is separate from the ordinary GRUB diagnostics ISO. The UEFI
firmware verifies one PE/COFF application containing the loader and its
embedded OPERtur diagnostic kernel. It opens no external kernel, config,
drivers, or installer. The application also checks that UEFI reports
`SecureBoot=1` and `SetupMode=0` before starting the kernel. The kernel
runs in RAM and does not initialize the internal storage drivers.

## Reproduce in a disposable VM

```sh
make -C os efi-diag
python3 -B os/tools/test_secure_diag.py --logs /tmp/opertur-secure-boot
```

The regression needs x86-64 Clang, GNU binutils with `i386pep`, OpenSSL,
systemd-sbsign or sbsign, mtools, xorriso, QEMU with `uefi-vars-x64`, and
OVMF with the matching host-variable firmware and enrolled-variable JSON
template. Use the test flags to override the Fedora OVMF paths. The test
creates a short-lived key and isolated VM variable stores. It tests both
optical and USB boot, rejection without the new certificate, and rejection
after a change to the signed kernel payload. It does not enroll a key on
the host or turn off firmware verification.

## Build with your own signing credentials

```sh
make -C os iso-diag-secure SIGN_CERT=/path/to/owner-cert.pem SIGN_KEY=/path/to/private-key.pem
```

The result is `os/opertur-uefi-diag-secure.iso`. Keep the private key out
of the repository and off the USB stick. Firmware must already trust the
matching public certificate (or explicitly authorize the image hash) in
its Secure Boot allowlist. Signing alone does not create that trust. A
QEMU test certificate is not trusted on a stock ThinkBook. This loader
boots directly from firmware; MOK enrollment alone does not add firmware
trust for it.

Adding owner trust on a physical laptop is a separate, deliberate firmware
change. It requires a way to append trust without clearing or replacing
vendor keys, plus a recovery plan. Do not reset Secure Boot keys or turn
Secure Boot off to test this build. Physical ThinkBook boot is unverified.

[UEFI Secure Boot and driver signing](https://uefi.org/specs/UEFI/2.10/32_Secure_Boot_and_Driver_Signing.html)
describes firmware image verification and the signature databases.

## Signed installer and installed disk (QEMU only)

The installer and the installed NVMe boot path both use a native EFI
application. The installed application contains its kernel; the installer
also contains a signed sparse disk template with the signed disk application
inside it. The sparse format keeps the optical EFI partition below the
El Torito sector-count limit. The installer still requires the explicit
confirmation phrase, a supported QEMU NVMe target, and an empty disk.
There is no unsigned GRUB step in this path. The ordinary GRUB and BIOS
targets are unchanged.

Build the minimal image with:

    make -C os iso-install-secure SIGN_CERT=/path/to/cert.pem SIGN_KEY=/path/to/key.pem

For the full networking and signed-package release, set both
OPERTUR_UEFI_CERT and OPERTUR_UEFI_KEY when calling
tools/build_network_iso.sh. This adds a separate Secure Boot ISO without
replacing the ordinary ISO. Use an explicitly trusted certificate only
in a disposable OVMF variable store for this procedure. The dev test
certificate does not establish stock laptop trust. Never copy a private key
into the release, touch a physical boot disk, or use the test store to
replace the trust store of an existing VM.

The installer serial log and the installed version command show the source
revision. In a source archive, use SOURCE_REV with its verified full
commit ID; a regular Git build detects the tracked worktree state.
A Secure Boot pass authenticates the EFI applications and embedded boot
payloads. It does not certify bare-metal behavior or authenticate every
mutable file on the installed root filesystem after installation. Repository
index and app package signatures remain a separate trust path.
