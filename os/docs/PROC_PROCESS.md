# Live process files

`/proc/<pid>/fd` enumerates the descriptor numbers present in the process's
VFS table. Ordinary file links contain their open-time VFS path. Pipe and
other anonymous endpoints have descriptive targets; they do not grant the
reader a new reference to a private handle. Network sockets use the same
per-process descriptor table; anonymous sockets
are labeled `socket:[fd]`. Read links can outlive a rename or
unlink as names, but reopening a pathname does not duplicate an existing
open-file description.

Descriptor labels are held through fork and dup and released on close,
descriptor replacement, successful close-on-exec, and process cleanup.
Read-only checks distinguish never-opened and closed descriptor slots.

`/proc/<pid>/exe` is the pathname supplied by the actual loader, not the
application's argv[0]. It is absent when execution started from an embedded
image with no path. `cmdline` is the exact bounded initial argv vector with
NUL separators and preserves empty arguments. Fork inherits it; a failed
exec changes neither file; a successful exec changes both.

The descriptor links, executable path, command line, and mappings are
available to the same effective UID or root. Memory contents use a stricter
self-only rule.

Run `python3 -B tools/test_stage8_proc_fd.py NEW_OUTPUT_DIRECTORY` after
building the native UEFI kernel and proc-fd fixture. It runs repeated
descriptor, fork, success/failure exec and close-on-exec checks at 1 and
16 vCPUs in disposable Secure Boot guests.

## Working-directory path tests

Native file calls resolve relative operands against the process working directory.
The signed VM fixture checks relative creation and removal on SFS and tmpfs,
parent traversal through symlinks on SFS, mount crossings, directory-only
trailing slashes, and inherited working directories after fork. This does not
add symbolic link creation to tmpfs.

## Memory accounting and raw access

`status` reports virtual, resident, and swapped KiB. Virtual size combines
reserved mmap ranges with the executable, stack, and other user pages
outside those reservations. Resident pages are counted per address space;
a shared resident page can be counted by each process that maps it.
`maps` includes reservations even before a fault and labels native image,
interpreter, stack, heap, and signal pages. For loader-copied pages the
label identifies their origin, not an on-disk byte offset.

`/proc/self/mem` is a read-only view of already resident, user-accessible
addresses in the native userspace window. The offset is the virtual address,
not a position in a sequential dump. A hole stops a read at the bytes
already copied, or fails if nothing was read. It does not fault in reserved
pages, read a supervisor mapping, or enable a debugger to read another
process. The self-only check also applies to inherited descriptors.

The signed fixture verifies reservation versus residency, an actual
fault on a file mapping, dynamic ELF execution, native range labels,
whole and partial reads, denial of foreign and inherited handles, and
denial of writes even when a read-only descriptor occupies stderr.

Page protections apply to the requested page span, not the entire originating
mapping. Permission changes keep shared backing references intact, preserve
neighboring mappings, and cannot make a read-only shared attach writable.
A resident `PROT_NONE` page is still resident for accounting, but raw proc
reads stop at it. Sockets and pipes are not file-mapping backings.
