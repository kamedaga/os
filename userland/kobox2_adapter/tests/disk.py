"""実機のrootfsに触れず、試験対象のELFだけを収録した一時GPTを作る。"""
from pathlib import Path
import runpy
import subprocess
import struct
import tempfile
import uuid


def edit_ext4(image: Path, commands):
    """試験用 GPT の第 1 パーティションだけをオフラインで編集する。"""
    with tempfile.TemporaryDirectory() as directory, image.open("r+b") as disk:
        partition = Path(directory) / "root.ext4"
        disk.seek(1 << 20)
        partition.write_bytes(disk.read(64 << 20))
        # debugfs は個々のコマンドの失敗でも 0 を返す。
        result = subprocess.run(["debugfs", "-w", "-f", "-", partition],
                                input="\n".join(commands) + "\n", text=True,
                                capture_output=True, check=True)
        if any(not line.startswith("debugfs ") for line in result.stderr.splitlines()):
            raise RuntimeError(result.stderr)
        disk.seek(1 << 20)
        disk.write(partition.read_bytes())


def prepare(base: Path, root: Path, files: list, *, permissive=False, rules=()):
    part = uuid.uuid4()
    fs = uuid.uuid4()
    tree = base / "fixture"
    (tree / "sbin").mkdir(parents=True, exist_ok=True)
    (tree / "sbin/root.elf").write_bytes(root.read_bytes())
    (tree / "sbin/root.elf").chmod(root.stat().st_mode & 0o777)
    policy = Path(__file__).resolve().parents[2] / "filed/policy/install.py"
    installer = runpy.run_path(str(policy))
    installer["install"](tree, permissive=permissive, rules=rules)
    disk = base / "fixture.img"
    with disk.open("wb") as dest:
        dest.truncate(68 << 20)
    subprocess.run(["sgdisk", "-n", "1:2048:+64M", "-u", f"1:{part}", disk], check=True)
    subprocess.run(["mkfs.ext4", "-q", "-F", "-U", str(fs), "-E", "offset=1048576",
                    "-b", "4096", "-d", tree, disk, "16384"], check=True)
    edit_ext4(disk, installer["label_commands"]())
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
