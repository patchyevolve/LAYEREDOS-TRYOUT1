"""Fast, VM-free tests for the installed full-VM launcher."""
import sys
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_full_vm import qemu_args, topology  # noqa: E402


class LauncherTest(unittest.TestCase):
    def test_same_profile_installs_offline_and_boots_disk_online(self):
        work, fw = Path("/tmp/private-run"), Path("/firmware.fd")
        iso = Path("/tmp/signed.iso")
        installed = qemu_args("qemu", fw, work, "kvm")
        installer = qemu_args("qemu", fw, work, "kvm", iso)
        self.assertEqual(installed[:installed.index("-boot")], installer[:installer.index("-boot")])
        self.assertNotIn("-kernel", installer)
        self.assertNotIn("-kernel", installed)
        self.assertNotIn("-cdrom", installed)
        self.assertIn(str(iso), installer)
        self.assertIn("none", installer[installer.index("-nic") + 1:])
        self.assertIn("user,id=wan,ipv6=off,restrict=off", installed)
        self.assertFalse(any("hostfwd" in arg for arg in installed))
        self.assertEqual(installed.count("-numa"), 3)
        self.assertTrue(any("force-secure-boot=on" in arg for arg in installed))

    def test_repository_is_explicit_and_bound_to_host_loopback(self):
        work, fw = Path("/tmp/private-run"), Path("/firmware.fd")
        normal = qemu_args("qemu", fw, work, "tcg")
        fixture = qemu_args("qemu", fw, work, "tcg", repository_port=31234)
        self.assertFalse(any("guestfwd" in arg or "hostfwd" in arg for arg in normal))
        self.assertFalse(any("hostfwd" in arg for arg in fixture))
        self.assertTrue(any("cmd:nc 127.0.0.1 31234" in arg for arg in fixture))
        for value in (-1, 65536, "example.com", True):
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                qemu_args("qemu", fw, work, "tcg", repository_port=value)
        with self.assertRaises(RuntimeError):
            qemu_args("qemu", fw, work, "tcg", Path("/installer.iso"), repository_port=31234)

    def test_topology_checks_cpu_ram_and_distances(self):
        log = (b"[ACPI] SRAT: 2 NUMA nodes, 3 memory regions\r\n"
               b"[ACPI] SLIT: node 0: 10 24 node 1: 24 10\r\n"
               b"[SMP] 3/3 AP(s) online\r\n"
               b"[NUMA]   region 0: base=0x0x0 len=0x0xA0000 node=0\r\n"
               b"[NUMA]   region 1: base=0x0x100000 len=0x0x1FF00000 node=0\r\n"
               b"[NUMA]   region 2: base=0x0x20000000 len=0x0x20000000 node=1\r\n"
               b"[NUMA]   CPU 0 -> node 0\r\n[NUMA]   CPU 1 -> node 0\r\n"
               b"[NUMA]   CPU 2 -> node 1\r\n[NUMA]   CPU 3 -> node 1\r\n")
        self.assertEqual(topology(log), [512 * 1024**2 - 384 * 1024, 512 * 1024**2])
        for old, new in ((b"CPU 2 -> node 1", b"CPU 2 -> node 0"),
                         (b"0x20000000 node=1", b"0x1000000 node=1"),
                         (b"10 24", b"10 20"), (b"2 NUMA nodes", b"1 NUMA node")):
            with self.subTest(old=old):
                with self.assertRaises(RuntimeError):
                    topology(log.replace(old, new))


if __name__ == "__main__":
    unittest.main()
