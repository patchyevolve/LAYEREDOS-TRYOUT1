# Upgrade and roll back an OPERtur app

This supports managed, dependency-aware apps installed from one already
trusted HTTPS repository. Standalone/offline packages, OS upgrades,
automatic updates and app-data migrations are not part of this feature.

```text
run /pkg.elf install dep-app
dep-app
run /pkg.elf upgrade dep-app
dep-app
run /pkg.elf rollback dep-app
dep-app
```

Use the signed v1 catalog for initial install, then publish the signed v2
catalog at a **higher repository revision**. App versions for upgrades use
one to four dot-separated, canonical numeric components (no leading zeroes).
An incoming version must be newer than both locally retained versions.
Use manual rollback again to return to the other retained generation instead
of trying to reinstall its already-retained version.

## What happens if it stops

An upgrade verifies the new signed index, app and exact library graph, and
stages every file in a new private directory. An interrupted download never
writes candidate package files. Only after the full candidate is flushed does
the package manager append a checksummed selection record on a fresh 4 KiB
block. A partial final record is ignored in favor of the last valid selection.
The shell and loader read the same format and the loader resolves libraries
from the selected generation only. A stopped upgrade leaves the complete old
or complete new generation, not a mixed app/library set.

One prior verified generation is retained locally. Rolling back switches
the activation record without contacting HTTPS or lowering the independent
persisted repository revision checkpoint. Rolling back can therefore never
authorize replay of an older signed repository index. Do not delete the
checkpoint to force an upgrade. If a hard stop leaves a repository lock,
confirm no package process is running before clearing only that stale lock.

Current and retained versions and their dependencies stay protected while
installed. Uninstall deactivates before deleting, and the journal's last
record is reserved for safe uninstall; this first release does not compact
active journals. Uninstalling removes both generations. This switches
program and library files, not data or running processes.

## Demonstration

See [PKG_DEPS.md](PKG_DEPS.md) for private HTTPS trust setup. Build independently
with `tools/build_dep_example.sh /path/to/new-v1 1.0` and
`tools/build_dep_example.sh /path/to/new-v2 2.0`. The app prints 42 in v1
and 84 in v2, using both separately packaged libraries in each version.
Build and sign each index with `tools/make_pkg_repo.py` and the corresponding
three package archives. Do not reuse a revision number for changed content.
A clean ISO contains no private repo or signing keys. Never distribute the
separate fault-injection build.
