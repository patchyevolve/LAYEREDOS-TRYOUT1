# One pinned HTTPS package repository

For native commands such as `tree`, see [PKG_COMMANDS.md](PKG_COMMANDS.md).
For apps with exact-version dependencies, see [PKG_DEPS.md](PKG_DEPS.md).
For upgrading or rolling back those apps, see [PKG_UPGRADE.md](PKG_UPGRADE.md).

From the maintained-crypto development image, repository installation uses:

```text
run /pkg.elf repo-trust TRUSTED_REPO_CONFIG_SHA256
run /pkg.elf install demo
```

The fingerprint is a 64-character lowercase SHA-256 of the exact trusted
configuration bytes. It is a **one-time trust input per configuration**,
not a different input for every archive. Obtain it through an independent
trusted channel and reuse it for this repository. OPERtur ships no
repository configuration or publisher keys. The locally built digest-only
package tool rejects this command.

## Publisher setup

Given bounded OPERtur USTAR packages, create a new staging tree on the
publisher's host (this command does not start a server):

```sh
python3 -B tools/make_pkg_repo.py --key publisher.pem --revision 1 \
  --expires "$(date -u -d '+1 day' +%s)" --out ./repo-webroot ./demo.pkg
```

Serve the resulting `repo-webroot/repo/` directory at the HTTPS origin's
`/repo/` URL. Publish releases together, not one file at a time. Keep the
private key offline or on a dedicated signing host. The guest uses the
same publisher key to authenticate the catalog and each package, with
separate signing domains. The tool only makes one version per name.

## Administrator setup

Prepare the following text on a trusted host; use real values rather than
the placeholders shown. Use lowercase ASCII, exact LF line endings, and
no additional lines. Export the publisher's RSA-3072 PKCS#1 DER public key
according to [the signed package guide](PKG.md). Check the publisher key,
CA file and resulting configuration fingerprints separately on the host.

```text
OPERTUR-REPO-1
host=repo.example
port=443
peer=-
ca=/repo-ca.der
ca-sha256=TRUSTED_CA_SHA256
key=publisher
key-sha256=TRUSTED_PUBLISHER_KEY_SHA256
floor=1
```

Install the configuration as `/pkg-repo.conf`, copy the verified CA
file to the named guest path and the verified publisher key to
`/pkg-keys/publisher.der`, and create `/packages` if needed. Use
root-owned files and directories not writable by group or others; no
symlink trust files. The CA path may be `/ca-bundle.pem` when its exact
bytes are pinned instead of a custom CA. `peer=-` uses IPv4 DNS;
an optional literal IPv4 selects a test peer but never changes the TLS
hostname. There is no plaintext, certificate, redirect, or trust
fallback. Read-only downloads may retry an interrupted authenticated TLS
connection once; certificate or invalid HTTP responses are never accepted
on a retry. A trusted platform clock is required; a repository index may
expire no more than seven days in the future. Fresh disks start at the
configured revision floor.

On the host run `sha256sum pkg-repo.conf` and independently confirm this
fingerprint before pasting it into the guest enrollment command. Enrollment
stores the independently verified fingerprint once as root, never replaces
an existing enrollment, and binds later installs to the exact config
bytes. A file in the guest does not by itself establish trust. To make a
single install without saving an enrollment, use
`run /pkg.elf install demo TRUSTED_REPO_CONFIG_SHA256`.

## Persistence and boundaries

The installer authenticates and checks the index first. It stores the
highest accepted revision and its exact digest in root-owned
`/pkg-repo.state` before making any package request. Equal revisions must
be byte-identical; lower revisions are rejected after reboot. An index can
advance this state even if the requested package is absent or the download
fails, so a bad transfer cannot reopen an older revision. Up to 256
advances are supported; a full, mismatched or damaged state fails closed.
Keep a trusted backup of the checkpoint. Do not delete it to bypass a
rollback check. Reconfiguring a repo needs an explicit administrator
migration of the trust config and revision floor. This is filesystem
persistence, not a defense against an administrator restoring the whole
disk or rewriting its contents offline. A stale `/pkg-repo.lock` after
a VM crash requires administrator inspection; don't clear it while a
client is running.

Archive and detached signature are downloaded into bounded memory, not
published on disk. A successful install must match the index's exact size,
digest, archive name and version, and verify its own detached signature.
No package files are written for malformed, refused or interrupted
downloads. Existing packages are never replaced. There are no dependency
resolution, upgrades, automatic repo enrollment or multiple repositories in
this release. The older explicitly pinned file-based commands are separate.

## Acceptance tests

From `os`, use the maintained-build `pkg.elf` with:
`python3 -B tools/test_pkg_repo.py --pkg /path/to/build-output/pkg.elf --out NEW_OUT_DIR`.
The test needs OpenSSL and netcat and serves on host loopback only, provisions ephemeral test trust
inside a disposable VM, and does not contact the public Internet.
