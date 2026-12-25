# First-boot owner setup and scoped sudo

The [full VM launcher](FULL_VM.md) enables this profile by default for new installations. The builder switches below allow explicit selection when building other test profiles directly. Neither changes existing disks.

This opt-in profile is separate from the quick launcher and the existing
pre-provisioned private image. Do not change the default installed system or
start Stage 10 for this work.

Pass `OPERTUR_FIRST_BOOT_SETUP=1` to `tools/build_network_iso.sh` along with the
same signing inputs as the private regular-user image. Create an owner-only
output directory first. Do not supply `OPERTUR_LOGIN_DB` at the same time.
The signed installer creates the filesystem; on the first boot from the
installed disk, the console asks for a local username and twice for a masked
passphrase. No account or default password is embedded in the image.

The owner is recorded as UID/GID 1000, but the session always starts without
root or ambient capabilities. The verifier is written to a private root-owned
database, synchronized and published without overwriting an existing record.
Only the admitted setup console can create that identity's private
`/home/<username>`. After a restart, authentication uses the same account
record. If the record was committed before the home was created, the same
owner can sign in and finish creation. Invalid or unreadable account state
must not open the administrator console.

## Signed package maintenance

To opt into the limited admin flow, also pass `OPERTUR_ENABLE_SUDO=1`.
`sudo pkg install NAME` shows the operation and prompts for the owner's
passphrase. It does not change the shell's identity. The privileged service
is started by PID 1; the client validates its kernel-reported local socket
identity, and the service validates the caller's owner UID/GID, the stored
verifier, and the bounded package name. It then invokes only the trusted
`/pkg.elf install NAME` path, with no user-supplied executable, environment
or working directory. There is no password caching, `sudo -s`, `sudo -i`,
arbitrary root command, or broad setuid execution in this profile.

The package manager still requires an administrator-provisioned repository
configuration, pinned signing key and trusted HTTPS settings. An image
without an enrolled repo fails the install explicitly rather than trusting
an arbitrary package source. The verification suite supplies a temporary
signed repository; it does not publish a repository or accept unsigned apps.

## Acceptance

- Run `tools/test_regular_user_image.py --first-boot --sudo ...` against the
  exact committed source. The fresh signed disk must allow setup once, reject
  mismatched and wrong passphrases, preserve both identity and downloaded
  file across a cold boot, and deny arbitrary sudo commands.
- Run `tools/test_sudo_packages.py` against the same source build and its
  maintained-crypto binaries. Confirm that the owner can install one valid
  signed package, that a non-owner and a wrong passphrase cannot reach the repo,
  that regular execution stays non-root, and that named local sockets report
  the correct peer identities.
- The setup test does not prove password rotation, migration of old account
  databases, recovery after a lost passphrase, hard power-cut recovery at
  every disk-write boundary, or full Stage 8 requalification.
