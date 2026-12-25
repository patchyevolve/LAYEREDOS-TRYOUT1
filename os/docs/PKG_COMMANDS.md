# Installing an OPERtur native command

This guide packages a native command. For dependencies and repository setup, see [package repository](PKG_REPO.md). For what was verified when installing and authorizing packages, see [Verification](VERIFICATION.md); this guide does not define a general sudo policy.

`tree` is an example native program, not a kernel builtin. Build it from the
OPERtur tree with its native libc. A Linux binary is not an OPERtur program,
even if both run on x86-64.

From `os/` on the build host:

```sh
make -j2 build/tree-c.elf
strip --strip-all -o /tmp/opertur-tree.elf build/tree-c.elf
python3 -B tools/make_command_pkg.py tree 1.0 /tmp/opertur-tree.elf ./tree-1.0.pkg
python3 -B tools/make_pkg_repo.py --key publisher.pem --revision 1 \
  --expires "$(date -u -d '+1 day' +%s)" --out ./repo-webroot ./tree-1.0.pkg
```

Serve `repo-webroot/repo/` from your approved private HTTPS origin and set up
guest trust and routing as in [PKG_REPO.md](PKG_REPO.md). A new ISO has no origin
or publisher enrolled. A native command runs with the console's privileges:
enrolling a publisher means trusting its code, not just its catalog. Don't
publish generated private keys or install a package from an unknown publisher.

At the installed VM's normal `OS>` prompt (after repo setup):

```text
run /pkg.elf install tree
tree -L 2 /etc
tree --help
run /pkg.elf remove tree
```

Without a path, `tree` uses the shell's current directory. Depth defaults to
four, and `-L` accepts 1 through 12. It displays but does not follow symlinks
and stops after 4096 entries. It has no external dependencies.

The kernel recovery shell resolves only eligible executable, root-owned
packages under a root-owned, non-group/other-writable `/packages`, with a
matching named receipt. Builtins still win. There is no global PATH search,
copy into `/bin`, or support yet for installed commands in pipes,
redirection, background jobs, or the optional userspace console. Only a package
explicitly signed as `format=command` and installed from the trusted HTTPS
repository is activated by the package manager; offline archive and bundle
behavior is unchanged. Admins who can write the trusted directory already
control executable files. Do not grant other users write access to that directory.

The package manager verifies the complete archive before writing it. It
publishes the command only after its receipt has been written and synced.
A power loss during local publication can leave a receipt or hidden staging
entry but not a partially written runnable command. Inspect those artifacts
before retrying; do not delete unrelated package receipts or the repository
rollback checkpoint. No package dependencies or upgrades are supported yet.

The automated private origin fixture generates throwaway TLS and signing keys.
It installs on a disposable VM and never publishes or contacts the Internet:

```sh
python3 -B tools/test_pkg_repo.py --pkg /path/to/maintained/pkg.elf \
  --tree /tmp/opertur-tree.elf --out new-command-test --cpus 16 --disk-mib 2048
```
