# Regular-user installer profile

The normal signed network image and quick `run.sh` keep their previous admin
console behavior. The regular-user profile is explicit and private: it uses
the existing login console, provisions one home per account, and locks the
recovery console when the login profile is active. A failed login never becomes
an admin session. This is not a multi-user service or a privilege-elevation tool.

From the `os/` directory in a clean checkout, create a private output folder and
generate the login database interactively. The helper asks for the passphrase
twice without echo. Do not put the passphrase on the command line or publish
the resulting database, SFS image, or personalized ISO.

```bash
umask 077
work=$(mktemp -d "$HOME/.cache/opertur-regular-user.XXXXXX")
python3 -B tools/mk_login_db.py "$work/accounts.db" --account alice:1001:1002
mkdir -m 700 "$work/image"
revision=$(git rev-parse HEAD)
OPERTUR_LOGIN_DB="$work/accounts.db" OPERTUR_AB_LAYOUT=1 BUILD=release \
  OPERTUR_UEFI_CERT=/absolute/path/to/your-ovmf-test-cert.pem \
  OPERTUR_UEFI_KEY=/absolute/path/to/your-ovmf-test-key.pem \
  bash tools/build_network_iso.sh "$work/image" "$revision" \
    /absolute/path/to/mbedtls-4.1.2.tar.bz2 /absolute/path/to/cacert-2026-12-03.pem
```

Enroll the matching **test** certificate only in the disposable VM's own OVMF
variable store, not on the host. Use the `opertur-secure-install-<revision>.iso`
output. Install to a fresh throwaway virtual NVMe disk using TCG (the installer
does not accept KVM). Shut down the installer, detach its ISO, then boot from
that disk. Never point this at the host or the existing installed VM.

On the installed guest, sign in as the account you provisioned. `id` should
report the assigned non-root IDs and `pwd` its own `/home/<account>`; `exit`
should return to login, not a privileged shell. Use the existing native
`run /https-get.elf --output filename HOST /path` client to save authenticated
downloads in the home directory. Ordinary users must not be given unsafe
write access to system executable paths to make package installation work.
An authenticated admin package-management path and a regular account running
a package by name on this exact personalized image are separate acceptance
gates. Do not interpret this profile as implementing `sudo`.

## Verify

`python3 -B tools/test_regular_user_image.py --unit` checks private database
handling and the owner/mode data used in the image. The same test entry point
accepts `--out NEW_DIR --revision SHA --mbedtls ARCHIVE --ca BUNDLE` for a
separate signed fresh-install test with generated, fixture-only accounts and
a public IPv4 HTTPS download. It runs one disposable QEMU guest at a time
and checks cold-boot persistence. This is not a new full Stage 8 acceptance
run, and it does not start Stage 10.
