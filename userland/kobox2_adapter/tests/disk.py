"""実機のrootfsに触れず、試験対象のELFだけを収録した一時GPTを作る。"""
from pathlib import Path
import subprocess
import struct
import uuid


def prepare(base: Path, root: Path, files: list):
    part = uuid.uuid4()
    fs = uuid.uuid4()
    tree = base / "fixture"
    (tree / "sbin").mkdir(parents=True, exist_ok=True)
    (tree / "sbin/root.elf").write_bytes(root.read_bytes())
    (tree / "sbin/root.elf").chmod(root.stat().st_mode & 0o777)
    disk = base / "fixture.img"
    with disk.open("wb") as dest:
        dest.truncate(68 << 20)
    subprocess.run(["sgdisk", "-n", "1:2048:+64M", "-u", f"1:{part}", disk], check=True)
    subprocess.run(["mkfs.ext4", "-q", "-F", "-U", str(fs), "-E", "offset=1048576",
                    "-b", "4096", "-d", tree, disk, "16384"], check=True)
    for name, data in {
        "root-partuuid": part.bytes_le, "root-uuid": fs.bytes, "root-fstype": b"ext4",
        "storage-policy": struct.pack("<QQQ", 384 << 20, 64, 256 * 1024 + 4096),
    }.items():
        (base / name).write_bytes(data)
        files.append(f"/etc/pacha/{name}={base / name}")
    return arguments(disk)


def arguments(disk: Path):
    return ["-device", "intel-iommu,intremap=on", "-drive",
            f"file={disk},format=raw,if=none,id=testdisk,snapshot=on",
            "-device", "pcie-root-port,id=rp1,addr=04.0,chassis=1",
            "-device", "nvme,serial=StorageTest,drive=testdisk,bus=rp1,addr=00.0"]
