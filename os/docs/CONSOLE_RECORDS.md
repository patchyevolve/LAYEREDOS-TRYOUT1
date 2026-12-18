# Console records and QEMU verification

Normal kernel logging publishes one line per record, with a 512-byte bound;
an unfinished formatted record is flushed when the call returns. Console
and TTY writes use the same renderer. Large records and separate writes
do not form a single transaction. A complete background line can still
appear after the shell prompt; this does not change the editor buffer.
Fatal diagnostics bypass the renderer lock and do not write to the
recent-log ring, so they can read it even if a CPU failed in the renderer.

To check the exact signed update, use a **disposable copy** of an installed
rc.3 A/B Secure Boot test disk and its launch kit. The test fixture expects
/update-proof to contain UPDATE_PRESERVES_OPER_DATA. Stage the update with
the kit's updater before running test_console_records.py REV --trial
--rounds 3 --panic from the copy's directory. The final boot deliberately
panics the guest; never use this harness on an important VM.

For the raw serial concurrency test, build the test-enabled multiboot
kernel (ENABLE_QEMU_SMP_WITH_NIC=1 and all six ENABLE_*_TEST flags enabled)
and run test_console_stress.py build/kernel.elf --cpus 16. Repeat with
--cpus 1. Both harnesses require pexpect and QEMU. Run one VM at a time
and ensure there is sufficient host memory before starting.
