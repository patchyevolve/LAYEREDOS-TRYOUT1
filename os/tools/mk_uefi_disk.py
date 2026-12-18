"""Build the fixed-capacity GPT disk the QEMU-only UEFI installer copies."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile

DISK_BYTES = 64 * 1024 * 1024
SECTOR = 512
ESP_START = 2048
ESP_SECTORS = 40 * 1024 * 1024 // SECTOR
SFS_START = ESP_START + ESP_SECTORS
ESP_TYPE = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
SFS_GUID = "0fc63daf-8483-4772-8e79-3d69d8477de4"

EFI_CONFIG = """insmod all_video
set gfxmode=1024x768x32,auto
set gfxpayload=keep
set default=0
set timeout=2
menuentry "Boot installed OPERtur" {
    echo "OPERtur installed GRUB platform: $grub_platform"
    multiboot2 (memdisk)/boot/kernel.elf opertur.uefi-disk
    boot
}
"""


def build_uefi_disk(kernel, rootfs, disk, efi_modules, *, signed_efi=None, slot_payload=None):
    standalone = shutil.which("grub2-mkstandalone") or shutil.which("grub-mkstandalone")
    tools = (standalone, shutil.which("mkfs.fat"), shutil.which("mmd"),
             shutil.which("mcopy"), shutil.which("sfdisk"))
    if not all(tools[1:]) or (signed_efi is None and not standalone):
        raise ValueError("UEFI install needs grub-mkstandalone, dosfstools, mtools and sfdisk")
    standalone, mkfat, mmd, mcopy, sfdisk = tools
    sfs_bytes = rootfs.stat().st_size
    if (not sfs_bytes or sfs_bytes % SECTOR
            or SFS_START + sfs_bytes // SECTOR > DISK_BYTES // SECTOR - 33):
        raise ValueError("SFS must be sector aligned and fit before backup GPT")
    with tempfile.TemporaryDirectory(dir=disk.parent) as tmp:
        scratch = Path(tmp)
        config = scratch / "grub.cfg"
        config.write_text(EFI_CONFIG)
        fallback = scratch / "BOOTX64.EFI"
        if signed_efi is not None:
            shutil.copyfile(signed_efi, fallback)
        else:
            subprocess.run([
                standalone, "-d", str(efi_modules), "-O", "x86_64-efi",
                "--install-modules=boot fat memdisk tar multiboot2 normal part_gpt echo all_video",
                "--modules=boot fat memdisk tar multiboot2 normal part_gpt echo all_video",
                "-o", str(fallback), f"boot/grub/grub.cfg={config}", f"boot/kernel.elf={kernel.resolve()}",
            ], check=True)

        esp = scratch / "esp.fat"
        esp_fat_bytes = 6 * 1024 * 1024 if slot_payload else ESP_SECTORS * SECTOR
        with esp.open("wb") as f:
            f.truncate(esp_fat_bytes)
        fat_flags = ["-F", "16", "-s", "1"] if slot_payload else ["-F", "32"]
        subprocess.run([mkfat, *fat_flags, "-n", "OPERTUR_EFI", str(esp)], check=True)
        subprocess.run([mmd, "-i", str(esp), "::/EFI", "::/EFI/BOOT"], check=True)
        subprocess.run([mcopy, "-i", str(esp), str(fallback), "::/EFI/BOOT/BOOTX64.EFI"], check=True)

        with disk.open("wb") as f:
            f.truncate(DISK_BYTES)
        layout = (f"label: gpt\nunit: sectors\n\n"
                  f"start={ESP_START}, size={ESP_SECTORS}, type={ESP_TYPE}, name=OPERtur-EFI\n"
                  f"start={SFS_START}, size={sfs_bytes // SECTOR}, type={SFS_GUID}, name=OPERtur-SFS\n")
        subprocess.run([sfdisk, "--no-reread", "--no-tell-kernel", str(disk)],
                       input=layout, text=True, check=True)
        with disk.open("r+b") as f:
            for start, image in ((ESP_START, esp), (SFS_START, rootfs)):
                f.seek(start * SECTOR, os.SEEK_SET)
                with image.open("rb") as source:
                    shutil.copyfileobj(source, f)
        if slot_payload:
            from os_update import initialize
            initialize(disk, slot_payload)
        subprocess.run([sfdisk, "--verify", str(disk)], check=True)
