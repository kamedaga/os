"""Run a North desktop with outbound networking and a persistent qcow2 disk."""
import argparse
import fcntl
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def prepare(directory, base):
    disk = directory / "north.qcow2"
    if disk.exists():
        if base is not None:
            raise SystemExit(f"{disk} already exists. Omit --base to resume it.")
        return
    if base is None:
        raise SystemExit("First launch requires --base /path/to/north.img")
    # 作成に失敗した差分を次回の起動ディスクとして扱わない。
    with tempfile.TemporaryDirectory(dir=directory) as temp:
        new = Path(temp) / disk.name
        subprocess.run(["qemu-img", "create", "-f", "qcow2", "-F", "raw",
                        "-b", str(base.resolve(strict=True)), str(new)], check=True)
        new.rename(disk)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", type=Path, help="read-only raw disk for the initial launch")
    parser.add_argument("--state", type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument("--virgl", action="store_true", help="use VirtIO GPU with VirGL and an SDL OpenGL window")
    args = parser.parse_args()
    base = args.base.resolve(strict=True) if args.base else None
    directory = args.state.resolve()
    directory.mkdir(parents=True, exist_ok=True)
    os.chdir(directory)
    # ディスクと EFI 変数は同じ VM の一組。初期化中も多重起動を防ぐ。
    lock = open("desktop.lock", "a")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        raise SystemExit("This desktop is already running.") from None
    os.set_inheritable(lock.fileno(), True)
    prepare(directory, base)
    ovmf = Path("/usr/share/OVMF")
    if not Path("vars.fd").exists():
        shutil.copyfile(ovmf / "OVMF_VARS_4M.fd", "vars.fd")
    log = Path(tempfile.mkdtemp(prefix="north-apt.", dir="/tmp"))
    print(f"Disk: {directory / 'north.qcow2'}\nLog: {log / 'serial.log'}", flush=True)
    os.environ["GDK_BACKEND"] = "x11"
    qemu = "qemu-system-x86_64"
    gpu = "virtio-gpu-gl-pci" if args.virgl else "virtio-gpu-pci"
    display = "sdl,gl=on" if args.virgl else "gtk,gl=off"
    title = "VirGL" if args.virgl else "APT"
    os.execvp(qemu, [
        qemu, "-name", f"PachaOS - North Linux - {title} (4 CPU + persistent)",
        "-machine", "q35,accel=kvm,kernel-irqchip=split", "-cpu", "host",
        "-m", "4096", "-smp", "4", "-display", display, "-monitor", "none",
        "-netdev", "user,id=net,ipv6=off",
        "-device", "virtio-net-pci,disable-legacy=on,iommu_platform=on,netdev=net,addr=05.0",
        "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf}/OVMF_CODE_4M.fd",
        "-drive", "if=pflash,format=raw,file=vars.fd",
        "-serial", f"file:{log}/serial.log", "-chardev", "null,id=keys",
        "-device", "pci-serial,chardev=keys",
        "-device", "intel-iommu,intremap=on,aw-bits=48",
        "-drive", "file=north.qcow2,format=qcow2,if=none,id=disk",
        "-device", "pcie-root-port,id=rp1,addr=04.0,chassis=1",
        "-device", "nvme,serial=StorageTest,drive=disk,bus=rp1,addr=00.0",
        "-vga", "none",
        "-device", f"{gpu},disable-legacy=on,iommu_platform=on,ioeventfd=on",
        "-device", "virtio-keyboard-pci,disable-legacy=on,iommu_platform=on,addr=06.0",
        "-device", "virtio-tablet-pci,disable-legacy=on,iommu_platform=on,addr=07.0",
    ])


if __name__ == "__main__":
    main()
