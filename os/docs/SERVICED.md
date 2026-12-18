# Opt-in service runner

Run `run /serviced.elf` from the recovery shell against an installed image
containing the runner. The supervisor does not replace the shell or itself act as PID 1.
By default it starts only when directly run. On an installed guest that already
contains the binary and configuration, create `/services.autostart` to launch
it at cold boot without taking the console away from the shell. Use
`rm /services.autostart` to disable the next boot. The marker must be a regular
root-owned file with no group or world write permission. Invalid service
configuration is rejected and does not stop the shell. Diagnostic media skip
autostart altogether.

The trusted `/services.conf` file has one declaration per line:
`name /absolute/path.elf dep[,dep...]-or-- retries [background|notify] [env:KEY=VALUE ...]`. For example:

```text
configure /setup.elf - 0
check /health.elf configure 1
```

Names use lowercase letters, digits, underscores or hyphens. The runner
accepts at most 16 services and 4096 configuration bytes. Blank lines and
lines beginning with # are ignored. Retries are 0–3 in addition to the first
attempt. Use a comma-separated prerequisite list with no spaces, or a single dash
for none. A one-shot dependent starts only after all prerequisites exit
successfully. Unknown or repeated prerequisites and cycles are rejected.
Missing/duplicate names and cycles invalidate the entire configuration
before any launch. Add `background` after the retry count to start a worker
concurrently after the one-shot jobs have run. Background workers may depend
on one-shot jobs; other jobs cannot depend on a background worker until the
worker uses `notify`. Failed background workers restart after a delay;
completed ones are reaped. The runner does not expand paths through a shell.

Add up to eight literal `env:KEY=VALUE` tokens after the retry count or
optional mode. Keys contain uppercase ASCII letters, underscores and
digits (not first); duplicate keys are rejected before launch. The
`KEY=VALUE` entry is limited to 127 bytes. Empty values and additional
equals signs are allowed, but spaces and shell expansion are not supported.
Only explicitly listed values are passed to each worker.

A `notify` worker runs in the background and receives a new marker path as
its first argument on each launch. After initialization and SIGTERM handler
setup, create an empty file at that path using exclusive creation and mode
0600. The runner requires a non-symlink, same-owner file not writable by
group or others. A background dependent starts only after the runner sees
that marker and the prerequisite is still alive. The runner gives up after
30 readiness checks (about three seconds on schedule), drains the timed-out
worker group, and applies the worker's retry budget. Cleanup removes the
marker on normal reap; a stale file from a different launch cannot
report readiness. This is a
cooperation protocol for trusted workers, not authentication between
same-user processes or ongoing health supervision. A worker waiting for
multiple ready dependencies starts only after all are ready.

Worker stdout and stderr append to `/services.log`. Concurrent workers may interleave output. Launcher status appears on
the console. To build a fixture image and exercise successful and unsuccessful
execs, graph validation, retries, cleanup and log persistence across cold boot,
run `bash tools/run_serviced_gate.sh OUT_DIR` from the os directory. It installs
only to a disposable VM disk. Use a regular directory with sufficient space
for the ISO and fixtures.

A cooperating controller in the guest can create `/tmp/serviced.stop` while
services run. Only a regular request file owned by the same user is accepted.
The runner stops launching or restarting workers, then walks service groups
in reverse order. It gives handled SIGTERM a 2.5-second grace period before
requesting termination of only that service group. Each member retires in its
own execution context, and the runner waits up to a further 2.5 seconds for
cleanup. A forced stop is reported as a failure even if cleanup succeeds.
An unfinished uninterruptible kernel wait is reported as not fully stopped,
never advertised as a successful stop, and not restarted.

The kernel assigns service-group ownership at fork, and descendants inherit
that ownership, including after exec or reparenting. A PID or foreground
process group alone does not confer authority. The active supervisor adopts
and reaps exited descendants. If a leader exits and leaves children, the
runner drains that group before retrying or satisfying dependencies. A one-shot
job has a 10-second startup deadline and also observes the stop request.
For a live dependency graph, exiting or timing out invalidates that
launch's readiness. The supervisor stops affected dependents in reverse
dependency order (including transitive dependents), then waits for the
provider's new readiness marker before resuming them in forward order.
Fan-in requires all prerequisites. Dependency-driven pauses do not spend
a worker's own retry budget, while its own start failures and nonzero exits
do. The budget belongs to this supervisor run. A normal provider exit does not retry; exhaustion leaves its
dependents stopped. If an affected group cannot drain, no implicated
provider is restarted over it. Unrelated branches remain running.
This is exit/timeout recovery, not a continuous health probe.

`bash os/tools/run_service_deps_gate.sh NEW_OUT_DIR` runs an isolated QEMU
gate: three dependent workers, a separate peer and a shared prerequisite,
delayed fresh readiness, reverse and forward ordering, retry exhaustion,
and operation of the recovery shell.

From the `os` directory, run `bash run.sh service-smoke` to verify the same
recovery behavior using the local direct/PVH build. It builds the kernel
and native service programs as needed, mounts a fresh test-only NVMe disk,
and prints the directory holding its serial log. It does not use your
current VM disk, an ISO, or the network. Add `--cpus 16` to test SMP instead
of the default one-vCPU profile. This does not replace the installed UEFI gate.

Run `python3 -B tools/test_ide_service_log.py` from `os` to validate native
startup and persistent `/services.log` appends on disposable IDE disks.
It runs two fresh-disk trials per 1- and 16-vCPU profile, with two cold boots
per disk. For a shorter check use `--cpus 16 --rounds 1`.

The recovery shell and unrelated processes are outside the service group.
An owned thread that is trapped in a kernel wait with no safe way to unwind
may not reach a return boundary within the deadline. This is not a general
POSIX kill or a whole-system shutdown interface.

Run the dedicated fixture with
`bash tools/run_service_lifecycle_gate.sh NEW_OUT_DIR`. It installs to a blank
scratch 2 GiB disk with one vCPU and tests separate cold-boot copies on one
and 16 vCPUs, including a CPU-bound leader, sleeping descendant, unauthorized
group control, recovery shell, one-shot timeout and orphan cleanup.

## Opt in to native PID 1

An installed development image also provides `/init.elf`. To enable it,
create a regular, root-owned, non-group/world-writable `/init.autostart`.
Copy the service declarations to `/etc/init.conf`, using trusted ELF files
at the filesystem root (for example, `/hello-dyn.elf`). Native init starts
the supervisor as a child. The kernel recovery shell remains available, even
on missing binaries or invalid configuration. If both autostart markers are
present, the native init marker takes precedence. Remove it to opt out at the
next boot. Diagnostic media never start native init.

A handled SIGTERM to PID 1 requests service shutdown only; it is not a
power command. The kernel recovery shell's `poweroff` and `reboot` (and the
same commands in the opt-in native console) use the orderly power path.
Only the root, registered console itself can use its request operation;
children do not inherit that permission or acquire a boot capability.
PID 1 instructs the supervisor via kernel request state, not a tmpfs file.
The supervisor stops groups in reverse dependency order. PID 1 waits for
the supervisor and any console child to exit, then asks the kernel to
finish. The kernel rejects finalization while a tracked service group is
still alive or while block-cache writeback fails. It does not force a VM
reset on either failure. The recovery shell remains separate; the panic
path is intentionally separate too.

Fresh networking reference ISOs carry `/init.autostart` and an empty,
trusted `/init.default`. PID 1 uses the latter only if `/etc/init.conf`
does not exist; an invalid local configuration never silently falls back.
No service is enabled by that default config. The native console remains
opt-in via `/init.console`. Remove `/init.autostart` to return to the
kernel-only boot on the next restart; older images and disks are not
migrated. The build's new path is intended for the qualified QEMU profile.

A trusted `/init.events` marker enables optional process-exit tracing
from the bounded per-boot typed event descriptor. Test the full opt-in and fallback path
with `bash tools/run_native_init_gate.sh OUT_DIR`.

Run `bash os/tools/run_init_power_gate.sh NEW_OUTPUT_DIR` from the repo root
for the disposable UEFI VM gate: three dependency-ordered services, a
failed start and retry, reverse stop, writeback, reboot, and recovery.
The syscalls and supervisor drain tracked service groups; this is not
a guarantee about unmanaged applications, CPU hotplug, or persistent
storage under physical power loss.

Not yet provided: making the native console the default, continuous health
checks, general argument
configuration, and log rotation.

The current SFS reports owner root through stat without persisting UID/GID.
The ownership and mode checks above do not establish a security boundary
against untrusted users who can modify the installed filesystem.
