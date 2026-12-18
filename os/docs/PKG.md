# Local package verification and installation

## Publisher-signed archives

The maintained-crypto development ISO supports detached RSA-3072/PSS
signatures with SHA-256, MGF1-SHA-256 and a 32-byte salt. It ships **no
publisher keys**. Root must enroll a public key obtained independently of
the package download. Never trust a key delivered alongside the package
unless you have independently verified its fingerprint. The normal local
build still supports the pinned-digest commands below; signed commands fail
closed without the maintained crypto library.

To sign an existing package on the publisher's host, keep the private key
outside the guest. Export the public key and sign the exact archive bytes
including any tar padding, prefixed with the ASCII string
`OPERtur-PKG-SIGN-v1` and a single LF:

```sh
openssl rsa -in publisher.pem -RSAPublicKey_out -outform DER -out publisher.der
sha256sum publisher.der
{ printf 'OPERtur-PKG-SIGN-v1\n'; cat demo.pkg; } |
  openssl dgst -sha256 -sign publisher.pem -sigopt rsa_padding_mode:pss \
    -sigopt rsa_mgf1_md:sha256 -sigopt rsa_pss_saltlen:digest -out demo.sig
```

After checking the public key's fingerprint on the host against the
publisher's independently supplied fingerprint, transfer the public key,
archive and detached signature to the guest. At `OS>`:

```text
mkdir /pkg-keys
cp /publisher.der /pkg-keys/publisher.der
chmod 0755 /pkg-keys
chmod 0644 /pkg-keys/publisher.der
mkdir /packages
run /pkg.elf verify-signed /demo.pkg /demo.sig publisher TRUSTED_KEY_SHA256
run /pkg.elf install-signed /demo.pkg /demo.sig publisher TRUSTED_KEY_SHA256
```

Replace `TRUSTED_KEY_SHA256` with the publisher key's verified lowercase
64-character SHA-256 fingerprint, obtained independently of the guest
key store and package. Pin the publisher key once through a trusted channel
rather than obtaining a new digest for every archive. The installer checks
the exact DER bytes against this pin on every operation; presence in the
guest key directory alone never establishes trust.

`publisher` selects the matching `.der` file in `/pkg-keys`; permitted
key IDs use lowercase letters, digits and non-leading hyphens, at most
32 characters. The root and key directories and selected regular key file
must be root-owned and not writable by group or others; symlinks are not
accepted for the key directory or key. `recover-signed` takes the same
arguments and authenticates before it changes a stage. Signed commands
never fall back to digest-only mode. Remove an enrolled key to prevent new
signed operations with it; this does not remove existing packages.

This authenticates offline input to an install or recovery. Installed
receipts still check local contents and do not retain publisher proofs.
There is no package repository, dependency resolution, update or
rollback protection, or automatic key enrollment.

Run the disposable VM gate with
`python3 -B tools/test_pkg_signed.py --pkg /path/to/build-output/pkg.elf --out NEW_OUT_DIR`
from `os`. The maintained ISO build produces that `pkg.elf`; the gate
creates temporary test keys and never enrolls a test key in the release.

## Independently pinned digests

Run `run /pkg.elf verify /demo.pkg TRUSTED_SHA256` from the guest shell.
Use the lowercase SHA-256 digest obtained independently from a trusted
publisher. A digest computed from the same untrusted download is not proof
of publisher identity. The verify command does not execute or install anything.

The deliberately small USTAR profile accepts a regular `metadata.ini`
first and a regular `data/payload` second, followed only by zero blocks.
The metadata format is exactly:

```ini
[package]
name=demo
version=1.0
```

The total archive is limited to 128 KiB. Additional members, links, alternate
paths, non-USTAR extensions, bad header checksums, truncation and digest
mismatches are rejected. The tool does not treat an HTTP repository as trusted.

On a guest you administer, create `/packages` once with `mkdir /packages`.
The installer requires a root-owned, non-symlink directory that is not writable
by other users. Root can run:

- `run /pkg.elf install /demo.pkg TRUSTED_SHA256`
- `run /pkg.elf info demo`
- `run /pkg.elf list`
- `run /pkg.elf remove demo`

Installation stages and flushes the pinned payload, then adds the final name
`/packages/demo` without replacing an existing file. It creates a hidden
per-package receipt recording the version and payload digest. The info command
checks the receipt against the current bytes. The list command scans up to
4096 directory entries in the SFS package directory and displays entries
whose receipts and payloads both verify. It ignores untracked and modified
files; it does not take a snapshot of concurrent edits. Removal takes the same per-name
staging lock and refuses directories, symlinks, and files that do not match
their receipts. Keep unrelated files out of the reserved directory. Payloads
installed before receipts were introduced will not be removed by this tool;
check and handle those manually.

No package scripts run. A receipt checks local contents, not publisher
identity. There is no dependency resolver, update command, or repository
client.

If an install stopped after both stage files were completely written, reboot
into the recovery shell and confirm there are no concurrent package operations.
Then run `run /pkg.elf recover /demo.pkg TRUSTED_SHA256` with the same
independently pinned archive. The command verifies both staging files and will
not adopt an unrelated inode, even if its contents match. It only publishes
missing links; conflicting, damaged or incomplete staging is left for manual
inspection. The recovery fixture reconstructs a partially published install
and cold boots before repair. This is not a guarantee of recovery from
arbitrary power loss.

Build and test it on a new disposable disk with
`bash tools/run_pkg_gate.sh OUT_DIR` from the os directory.

## Multi-file bundles

For a bounded local install with more than one member, add
`format=bundle` as the line after `version` in `metadata.ini`. Provide
two to eight regular `data/<name>` members. Names are flat, unique and
lowercase, beginning with a letter or digit, and may include dots, dashes
and underscores after the first character. The complete archive must fit
the same 128 KiB limit. Nested paths, directory entries, links, extra
metadata, and duplicate names are refused.

For example, create a USTAR archive with explicit members:

```sh
tar --format=ustar -cf sample.pkg metadata.ini data/config data/readme
sha256sum sample.pkg
```

The guest uses the same pinned `verify`, `install`, and `recover` commands.
Use `run /pkg.elf members sample` to list the members or
`run /pkg.elf read sample config` to read the named member after verifying
the whole installed bundle. `list`, `info`, and `remove` also work. The
installation uses one verified bundle under `/packages/sample`, not a
set of independently exposed files. Running or unpacking package members
into the global filesystem, repositories, updates and dependency
resolution are not included.

Before publication, the package program writes the pinned archive and its
digest header to an exclusive reserved stage, flushes the block cache and
checks the staged bytes. A single hard link publishes all members together
without replacing an existing name. Readers refuse a missing or corrupt
bundle. An abruptly interrupted install can leave a hidden stage, but not
an accepted subset of its files. On a quiescent guest, `recover` with the
same pinned archive either checks the existing publication, publishes a
complete matching stage, or restarts a matching truncated stage. A foreign
stage or a conflicting final inode is left alone. Do not use recovery as a
concurrent install/update command. An interrupted removal can leave a
reserved lock requiring inspection.

The crash gate kills a disposable QEMU process after flushing a partial
stage and separately after flushing publication. The QEMU host stays
running and may retain writes in its own page cache. This exercises a
VM-process crash, not physical power loss or a hardware flush guarantee.
