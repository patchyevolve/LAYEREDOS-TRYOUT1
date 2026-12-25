# In-guest OS updates (QEMU Secure Boot)

Each signed A/B boot slot contains its own trusted native updater.
The updater stages the inactive slot. It does not reboot the VM, update
the data filesystem, or convert a disk without the A/B boot layout.

From the guest native console, type `recovery` first. At the `OS>`
prompt, run the slot's updater as the guest administrator:

```
run /os-update.elf <trusted OS configuration SHA-256>
```

The configuration is separate from the application package repository.
A seed can optionally include root-owned `/os-update.conf`,
`/os-update-ca.der` and `/os-update-key.der` from an explicitly chosen
profile. Do not type a fingerprint from an unverified source. In the
guest, run `reboot` when ready; the new slot becomes permanent only
after the existing native PID 1 boot-ready call. If a trial crashes or
hangs, power-cycle the VM. The selector then boots the previous slot.
There is no automatic reboot watchdog.

## Trust and persistence

* Same-origin HTTPS uses the configured pinned CA and verifies the
  hostname. RSA-PSS authenticates the OS manifest with a separate
  pinned, root-managed publisher key. The manifest has a distinct domain
  and x86-64 format, a monotonic release sequence, UTC expiry, exact
  bounded size, and a SHA-256 digest of the independently signed EFI image.
  Payloads are fetched in bounded 64 KiB requests; the complete digest
  is checked before handing any bytes to the staging syscall.
* The staging syscall requires guest root and a dedicated capability.
  The recovery shell grants it only at the fixed updater path to bytes
  built into the current signed slot, not to any disk file. The exact ELF
  is checked against its build digest before embedding. The trusted client
  authenticates the manifest, and rolls forward or back with the kernel.
  The kernel independently checks the digest both before writing and
  against durable readback, and restricts writes to the inactive slot
  and alternating selector records on the installed NVMe A/B layout.
  On trial boot the UEFI firmware independently authenticates the EFI
  executable. This is not a defense against compromised guest root or
  a host that rewrites the whole disk, trust store, or snapshot.
* An image write cannot arm the trial until its durable readback matches.
  The CRC-protected selector also records the highest staged release,
  including across failed trial rollback. Publish the corrected image
  with a higher sequence after a failed trial, rather than replaying the
  same manifest. Use the current host fallback updater if needed; older
  host updater versions did not preserve the guest release checkpoint.
* The QEMU profile forwards only the configured localhost repository.
  The demo server paces large responses to suit the emulated NIC.
  It is not evidence for physical NVMe, public repository deployment,
  firmware on real hardware, or doing full system/userland upgrades.

`tools/os_guest_repo.py` creates a private localhost trust profile, signs
an OS manifest for an already firmware-signed EFI image, and serves the
repository. Do not distribute the private CA or manifest keys. The
disposable release demo includes a TLS server key for localhost serving,
not the manifest or firmware signing keys.

`tools/test_guest_os_update.py` exercises the installed CLI through the
exact Secure Boot QEMU launcher; it writes only a disposable test disk.

The full negative-test workflow uses a private, disposable signed A/B image
with `OPERTUR_TEST_STALE_UPDATER=1` and a local update seed. This puts the
old verifier on the mutable disk solely to verify that it can execute but
cannot stage a slot through an alternate path. Default images do not seed
this file; the trusted updater is embedded in the signed boot slot.
