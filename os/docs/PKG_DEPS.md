# Exact-version native app dependencies

OPERtur can fetch and install an app and its separately signed libraries with one
command. The first profile is deliberately small: one app, no more than seven
libraries in its graph, at most four direct requirements per package, one
trusted repository, and one exact version for each package in the signed index.

```text
run /pkg.elf install dep-app
dep-app
run /pkg.elf list
run /pkg.elf info dep-app
run /pkg.elf remove dep-app
```

Set up an approved private repo first using [PKG_REPO.md](PKG_REPO.md).
A clean ISO ships without a repo, a publisher key, or the example installed.
Publisher trust authorizes running native code with the recovery shell's
privileges. The example sources and binary packages are separate: `dep-app`
calls `depmath`, which calls `depbase`; the expected result is 42.

## Build and sign

From `os/`:

```sh
bash tools/build_dep_example.sh /path/to/new-example-folder
python3 -B tools/make_pkg_repo.py --key publisher.pem --revision 1 \
  --expires "$(date -u -d '+1 day' +%s)" --out ./repo-webroot \
  /path/to/new-example-folder/{dep-app,depmath,depbase}.pkg
```

Only serve the generated webroot, never the private key. For your own
packages, use `make_command_pkg.py --kind app` or `--kind library`, with
repeatable `--requires NAME=VERSION` arguments. The native dynamic app must
use `/ld.so`; each library must use a SONAME of `NAME-VERSION.so` and no
interpreter. The actual ELF `DT_NEEDED` list must match the package's signed
direct requirements. An installed app loads only from its private directory,
not the current directory, a global search path, or inherited settings.
This profile targets the existing native OPERtur ABI, not Linux binaries.

## Activation and removal

The client authenticates the index and each complete archive, verifies the
exact graph (including transitive dependencies), and then stages the files.
The repository rollback checkpoint may advance during an unsuccessful install,
but rejected downloads do not create app files. The app becomes discoverable
only when its complete, synced staging slot has an activation marker. On
uninstall the marker is removed first. A stopped installation before activation
is not runnable; the next attempt may safely clean an unpublished staging slot.
After a hard stop, if the global repository lock remains, inspect it and confirm
no package operation is running before removing that stale lock. Do not remove
the rollback checkpoint.

Libraries live privately with their owning app. This milestone does not install
standalone global libraries, deduplicate across apps, or
resolve version ranges. A library name still required by a managed app cannot
be removed with the package CLI; remove the app to remove its private copy.
Different apps may carry different library versions without sharing them.
Legacy standalone, offline signed bundles, and the existing `hello-dyn` path
remain separate.

See `tools/test_pkg_deps.py` for isolated HTTPS acceptance. The optional hard-stop
test requires a separate, explicitly built fixture package executable
(`OPERTUR_DEP_CRASH_FIXTURE=1`); never distribute that fixture as a release.

For an explicit managed app upgrade or rollback, see [PKG_UPGRADE.md](PKG_UPGRADE.md).
