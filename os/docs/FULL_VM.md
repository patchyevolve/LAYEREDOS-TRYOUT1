# Install OPERtur in a disposable VM

Use the full VM launcher for an installed system. The quick run.sh path
boots the development kernel directly and does not test installation,
Secure Boot, or two-node NUMA.

The full launcher builds from a committed revision, creates a private 2 GiB
virtual NVMe disk, and uses an OVMF test trust store. It does not enroll host
firmware keys or write to an existing VM. The guest uses four vCPUs and 1 GiB
of RAM over two virtual nodes. The installer runs offline; disk boots can
make outbound IPv4 connections. No inbound ports are forwarded.

## Prepare a disk and install yourself

From os/, use a new work directory and the pinned inputs accepted by
tools/build_network_iso.sh:

    ./run-full-vm.sh prepare --ref HEAD \
      --mbedtls /path/to/mbedtls-4.1.2.tar.bz2 \
      --ca /path/to/cacert-2026-12-03.pem \
      --work "$HOME/.cache/opertur-fresh-1"
    ./run-full-vm.sh install --work "$HOME/.cache/opertur-fresh-1"

At the installer prompt, confirm INSTALL UEFI nvme0. After the installer
reports completion, exit QEMU with Ctrl+A then X. Boot the disk without media:

    ./run-full-vm.sh boot --work "$HOME/.cache/opertur-fresh-1"

Choose the owner username and passphrase at the first-boot prompt, then sign
in. Use id, pwd, touch, ls, and run /hello-dyn.elf to check normal-user
operation. Exit returns to login, not a root prompt. Cold boot again to
confirm the same login and file still work.

The manual installer does not enroll a package repository. Package-only
sudo needs a separately approved signed repository; it does not grant a
root shell. See [Owner setup and sudo](OWNER_SETUP_AND_SUDO.md).

## Run the automated checks

Use verify in place of prepare with the same pinned inputs, a new work
directory. Owner setup is the default for new full-VM installs; the older
admin test profile requires --legacy-admin-console. Add --package-fixture only for the disposable
test: it enrolls a temporary pinned repository and forwards only its guest
endpoint to the test server on host loopback. Do not use that image as a
manual installer. The successful report records the source revision and image
hash, interrupted setup, persisted login and file, native app execution, and
an independently verified public HTTPS digest. The package fixture also
checks that the signed package installs through sudo and runs after a cold
boot as the normal user.

Use TCG for this combined check. Existing clock trust policy limits signed
package and HTTPS operations on KVM. The launcher requires at least 6 GiB of
available host RAM. This is installed-VM evidence, not a full Stage 8 rerun
or proof of hardware support.
