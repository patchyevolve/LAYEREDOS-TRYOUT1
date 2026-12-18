# System path transactions

This design adds a second install format without changing the existing
single-command, bundle, dependency closure, or OS A/B formats.

1. Verify publisher signature and, for HTTPS, the signed repository index
   before staging anything. Require one regular archive member per [files]
   entry. Reject duplicate owners, ancestor collisions, aliases, unknown
   archive entries, and paths outside /usr/bin, /usr/lib and /usr/share.
2. Keep the active package database and complete file tree in one
   generation. Under a process-owned writer lock, copy unchanged files
   from the committed generation and stage the new package bytes. Do not
   follow symlinks in the staging hierarchy. Hash the files, validate the
   new ownership manifest and sync them before marking the generation ready.
3. Change one of two alternating, checksummed selector records after the generation
   is ready. /usr is provisioned only if free or already the exact managed
   symlink; an administrator's existing tree is never replaced. The kernel
   resolves /usr through /pkg-view/active to the selected generation.
   Staging paths are never reached through /usr. Already open files continue
   to use the generation from which they were opened.
4. Removal creates a generation without that package's files. Rollback can
   point to the previous complete generation only when the named package
   is the only package changed by that transaction. A torn selector preserves the
   last committed view. The checksum header and final sector must agree about
   which sequence they contain, so partially overwriting an older selector
   cannot activate the new tree. An abandoned candidate can be discarded;
   do not recycle anything already opened through the active view this boot.
5. Verify independently: manifest/parser bounds and compatibility;
   real signed install and lookup; conflict and permission denial; upgrade,
   removal and rollback; killing only the test VM before, during and after
   publication; and exact same-release fresh installs on Secure Boot with
   1 and 16 vCPUs. A low-level selector test is not signed package-manager
   qualification.

System package scripts are not executed by this format. Script support
requires its own privilege and failure/recovery model before it is enabled.

## Current bounds and commands

- `pkg install NAME` and `pkg upgrade NAME` require the trusted HTTPS repo.
  Offline use takes `install-signed` or `upgrade-signed`, absolute archive and
  signature paths, publisher ID and its trusted public-key fingerprint.
- `pkg list`, `pkg info NAME`, `pkg remove NAME` and `pkg rollback NAME` handle
  system packages as well. File hashes and ownership are recorded per view.
- This implementation accepts up to eight members per archive and 32 active
  destinations. It retains any generations that could still have open
  handles from this boot. The next cold boot provides a reclamation fence:
  a later package write can collect older trees unless they are referenced
  by either valid bank, or were active or retained when this boot started.
  A conservative per-boot staging budget can require a cold boot before
  more changes. The old 12-change lifetime cap is gone.
- Unsigned or hash-only archives cannot publish system files. Local users'
  existing /usr and non-package paths are not migrated automatically.

## Reproduce component qualification

With the native UEFI build in `build/`, run the fixtures below one at a time
from `os/`. Use an unused output directory. These are component tests on
disposable Secure Boot disk images, not proof of the published installer.

- `python3 -B tools/test_pkg_system_view.py NEW_DIR` checks the selector,
  writer ownership, stable open handles and guest power cuts.
- `python3 -B tools/test_pkg_system_install.py --pkg FIXTURE_PKG --out NEW_DIR`
  requires the special fault-injection package binary: enable
  `OPERTUR_DEP_CRASH_FIXTURE=1` only in that test build. It covers trust,
  conflicting ownership, preserving an unmanaged /usr, and three cut points.
- `python3 -B tools/test_pkg_system_repo.py --pkg RELEASE_PKG --out NEW_DIR`
  installs and upgrades through temporary loopback HTTPS with ordinary
  commands and then rolls back. No daemon or public repo is installed.

Create an unsigned archive locally with
`python3 tools/make_system_pkg.py NAME VERSION NEW.pkg INPUT=/usr/bin/NAME`.
For documentation or data, use a path under `/usr/share`. The command does
not publish anything. Use the existing `make_pkg_repo.py` signer and normal
repository setup, and retain the publisher private key outside the repo.
