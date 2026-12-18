# Installed VM acceptance through Stage 8

Scope: the layers up to and including the userspace service layer described
in ROADMAP.md. DOOM, the graphical desktop, speculative hardware support,
and the optional large-disk sweep are outside this gate. Existing user disks
are not candidates for migration or testing.

Use one reproducible QEMU UEFI NVMe VM as the reference (512 MiB RAM, one
vCPU initially, sparse disk). Keep the ISO identity, build flags, firmware,
virtual hardware, serial log, expected markers and actual result per run.
Old roadmap percentages are not proof. Test what the code already has before
writing a replacement. A fixture build is not a packaged-release pass.

| Order | Gate | Observable pass |
|---|---|---|
| 1 | Storage | Fresh install, repeated cold boots; 64 MiB patterned single file checked byte-for-byte after reboot, space reclaimed; clean ENOSPC; v1 data and format preserved on a disposable copy. Check recovery after an interrupted write separately. |
| 2 | Boot, kernel and userspace | Repeated native static/dynamic ELF launches, failure recovery, fork/exec/wait cleanup, timer and memory checks, interactive shell and persistent config. Re-run relevant suites with the selected VM profile and explicitly separate one- and two-vCPU results. |
| 3 | Network and IPC prerequisites | Controlled local HTTP fixture with exact bytes; separately exercise DNS, normal socket shutdown and resource cleanup. Test shared memory attachment/removal, epoll wake and timeout, and then the missing message queue / notification APIs that services rely on. |
| 4 | System views and init | Validate actual procfs/sysfs contents and permissions. An opt-in init must start userspace services without taking over or breaking the recovery shell on a failed boot. |
| 5 | Supervisor | Three fixture services, dependency order and cycle refusal, crash restart with bounded retry, child exit/reaping, service state, stdout/stderr logs, then reverse-order shutdown and sync. Test through repeated runs and from a cold boot. |
| 6 | System events and packages | VM-local process/service events reach a subscriber. Install and remove a verified test package on the installed disk; reject damaged or untrusted packages and paths outside the package root. Verify interrupted install recovery and persistence across reboot. |

Do not call Stage 8 complete if any documented required behavior is still
missing. Record the precise remaining gaps instead of silently narrowing the
roadmap. The existing working VM and old release ISO stay unchanged.

## Verification ledger

These are feature-level passes on separate, disposable installed VM fixtures.
They do not together certify the packaged ISO or every item in the roadmap.
Run host scripts from the os directory with a fresh output directory.

| Gate | Evidence | Still open |
| --- | --- | --- |
| Storage | SFS v2 64 MiB patterned readback over a cold boot, reclamation, ENOSPC protection, and v1 compatibility. A separate forced-stop trial preserved a synced 64 KiB file and prior guard file (run_sfs_cut_gate.sh). | Not a guarantee for arbitrary interrupted writes, earlier releases, or hardware. |
| Processes | Native static and dynamic execution from shell and supervisor; quoted and empty arguments; failed exec preserves the caller (run_argv_gate.sh, run_exec_image_gate.sh). | Wider scheduler qualification; the 270-cycle wait/reap fixture passed. |
| Networking | Exact networking ISO from 520829f passed on one and two QEMU TCG vCPUs: IPv4 DHCP and off-link resolver, routed IPv6 TCP/UDP, A/AAAA and CNAME follow-up, DNS TCP fallback, and certificate-verified TLS 1.3 via the shipped HTTPS command. The command rejected wrong hostnames, unknown and expired certificates, invalid time, and missing entropy. See NETWORK_ISO.md and the delivered acceptance ledger. | Public networking and hardware were not qualified. DNS uses IPv4 resolver transport, and HTTPS proof used IPv4. Not a browser or full Stage 8 qualification. |
| IPC | Direct POSIX and System V mappings and lifetime checks; priority queues with blocking send/receive, relative timeouts, attributes and one-shot local SIGUSR1 notifications; ten pollable event descriptors; timer and blocked-signal notifications (see SERVICE_IPC.md). | Full POSIX queue ABI, larger resource limits and broader notification scopes remain open. |
| System views and services | Existing startup graph, readiness, retry, environment, logging and native PID 1 gates; separate owned service groups passed forced stop, descendant reaping, one-shot deadline, supervisor authorization and recovery-shell checks on one vCPU and on 16 vCPUs with single-threaded TCG (run_service_lifecycle_gate.sh). | Full concurrent runtime acceptance on 16 vCPUs with multithreaded TCG remains open. A nested-worker startup exited QEMU before any stop request on both the service candidate and the unchanged boot-release kernel. Uninterruptible kernel waits and continuous health checking are not qualified. |
| Native console | Opt-in userspace console, normal program launch, inherited pipe lifetime, foreground Ctrl+C, idle Ctrl+C, recovery prompt after exit and opt-out cold boot (run_session_console_gate.sh). | Full interactive job control and graphical consoles are not part of this check. |
| Events and packages | Existing process events plus separate PID-1-only activity journal for successful VFS namespace changes and the sampled e1000 link; installed QEMU epoll, overflow, authorization, and real link down/up plus opt-in init trace passed (run_service_activity_gate.sh). Pinned single-file packages still pass. Two real QEMU process cuts showed atomic visibility and pinned recovery of bounded multi-file bundles, followed by cold-boot readback of both files and removal (run_pkg_bundle_gate.sh). | No general hardware hotplug, content watches, repositories, or dependencies. Bundle cuts do not qualify physical power loss, individual global filesystem unpacking, or arbitrary storage failure. |

The service fixture reference profile is UEFI QEMU TCG, initially one
vCPU. An independently delivered networking/base ISO from 1721084 qualified
fresh install, persistence and isolated networking at 1024 MiB RAM,
2048 MiB NVMe and 16 vCPUs. That does not qualify hardware, KVM or all of
Stage 8. Its installer recovered stalled QEMU NVMe reads without replaying
uncertain writes.

## Opt-in native console

On a newly installed development image, use the kernel recovery prompt to
create trusted root-owned markers with `writefile /init.autostart enabled`
and `writefile /init.console enabled`, then reboot. Without those markers
the kernel recovery prompt remains the default. At `USER>`, `run /path.elf`
hands the foreground terminal to that process group. Ctrl+C is directed at
that foreground group; Ctrl+C at an idle prompt doesn't exit the console.
Use `exit` to return to recovery, which continues to run independently
of supervision. Remove `/init.console` from recovery to keep the recovery
prompt on subsequent boots.

For a QEMU console attached to a host terminal, use a stdio serial
character device with `signal=off` so Ctrl+C reaches the guest rather than
terminating QEMU. Use `poweroff` from recovery to exit the VM. This is an
opt-in foreground console, not a full replacement for the recovery shell
or a claim of complete Stage 8 job control.

To reproduce console acceptance from the source tree, run
`bash os/tools/run_session_console_gate.sh /path/to/new-gate-directory`.
It defaults to one and two guest CPUs. Set `OPERTUR_CONSOLE_PROFILES=16`
for the optional 1 GiB, 2 GiB, 16-vCPU profile. Each run uses new temporary
NVMe disks and verifies foreground interruption, normal exit, and the
opt-out boot after removal of the console marker.
