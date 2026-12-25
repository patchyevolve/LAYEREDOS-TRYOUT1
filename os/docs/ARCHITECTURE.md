# Architecture and build map

The [build guide](Makefile.md) maps entry points to artifacts. Runtime details that are easy to miss live next to the code: the [kernel invariants](../src/kernel/INVARIANTS.md) describe memory ownership and locking, and the [reliability audit](KERNEL_RELIABILITY_AUDIT.md) records why several normal-exit and disk-error paths were changed.

Start with [kernel main](../src/kernel/main.c) for the initialization order. The important dependencies are platform and physical memory, then virtual memory and scheduling, then processes and I/O, then native userspace.

| Component | Source entry points | Responsibility |
| --- | --- | --- |
| Boot and firmware | [boot](../src/boot/), [EFI](../src/efi/), [linker script](../linker.ld) | Enter the x86-64 kernel and establish early mappings. The native Secure Boot path loads an embedded kernel; the ordinary development ISO uses a separate GRUB path. |
| Platform and CPUs | [HAL](../src/kernel/hal.c), [ACPI](../src/kernel/acpi.c), [APIC](../src/kernel/apic.c), [SMP](../src/kernel/smp.c) | Set up interrupts, timers, firmware topology, secondary CPUs and inter-processor signals. SRAT describes CPU and memory affinity; SLIT describes node distances when provided. |
| Memory | [PMM](../src/kernel/pmm.c), [VMM](../src/kernel/vmm.c), [kernel allocator](../src/kernel/kmalloc.c) | Track physical pages, manage address mappings, and provide kernel allocations. NUMA allocation prefers local pages but requires one contiguous run for a multi-page request. |
| Scheduling and processes | [scheduler](../src/kernel/sched.c), [context switch](../src/kernel/ctx.S), [synchronization](../src/kernel/sync.c), [processes](../src/kernel/process.c), [ELF](../src/kernel/elf.c), [syscalls](../src/kernel/syscall.c) | Schedule threads and handle wakeups, set up process address spaces, load programs, and expose operations to userspace. |
| Storage and files | [block layer](../src/kernel/block.c), [NVMe](../src/kernel/nvme.c), [VFS](../src/kernel/vfs.c), [SFS](../src/kernel/sfs.c), [journal](../src/kernel/journal.c), [tmpfs](../src/kernel/tmpfs.c) | Dispatch file operations to the appropriate backing filesystem, journal selected SFS metadata, and route block I/O to devices. Duplicated regular files share position on SFS and tmpfs; that does not imply the same semantics for all streams. |
| Networking | [NIC driver](../src/kernel/e1000.c), [network core](../src/kernel/net.c), [TCP](../src/kernel/tcp.c), [DNS](../src/kernel/dns.c), [HTTPS tooling](../src/https/), [TLS](../src/libtls/) | Connect devices to Ethernet, IP, transport, sockets and native clients. Public HTTPS verification covers IPv4 in an explicitly network-enabled QEMU profile. |
| Userspace and recovery | [native runtime](../src/lib/libuser/), [init](../src/boot/init-c.c), [service supervisor](../src/boot/serviced-c.c), [user console](../src/boot/session-console-c.c), [recovery shell](../src/kernel/shell.c) | Native ELF runtime and PID 1 start and supervise userspace. The privileged recovery shell remains a separate path. |
| Build and acceptance | [Makefile](../Makefile), [tools](../tools/) | Build kernel and application artifacts, assemble root filesystems and boot media, and run disposable VM gates. |

**Boot to program:** firmware or the development loader → platform and memory initialization → scheduler and CPU bring-up → storage and root mount → native PID 1 and console → ELF program and system calls.

**File operation to storage:** system call → VFS descriptor → SFS or tmpfs → block device for persistent changes. SFS applies journal transactions to supported metadata updates; read [the reliability audit](KERNEL_RELIABILITY_AUDIT.md) for tested error and recovery boundaries.

**Build versus acceptance:** debug and release builds compile and link; regular and signed images are different artifacts. `make -C os test-all` rebuilds the debug test kernel, starts QEMU and prints matching results. Review group counts and failures, not only its exit code. Exact signed installer and service acceptance is a separate gate. See the [Secure Boot guide](UEFI_SECURE_BOOT.md) and [verification record](VERIFICATION.md).
