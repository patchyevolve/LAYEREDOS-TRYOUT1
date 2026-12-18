"""Select the recovery prompt in both old and default-native boot images."""
from os import readlink
from pathlib import Path

PROMPTS = (b"OS> ", b"USER> ")


def guest_input(pid, send, data):
    if Path(readlink(f"/proc/{pid}/exe")).name != "qemu-system-x86_64":
        raise RuntimeError("refusing to send keyboard input to a non-QEMU process")
    send(data)


def recover_guest(vm, timeout=45):
    """Call after matching an actual echo response, not the transient boot prompt."""
    prompt, _ = vm.wait_for_any(PROMPTS, timeout)
    if prompt == PROMPTS[1]:
        guest_input(vm.process.pid, vm.send, b"recovery\r")
        vm.wait_for(b"Recovery console restored.", timeout)
        vm.wait_for(PROMPTS[0], timeout)


def recover_pty(vm, timeout=45):
    """Call after matching an actual echo response on a pexpect QEMU PTY."""
    if vm.expect_exact(PROMPTS, timeout=timeout):
        guest_input(vm.pid, vm.send, b"recovery\r")
        vm.expect_exact(b"Recovery console restored.", timeout=timeout)
        vm.expect_exact(PROMPTS[0], timeout=timeout)
