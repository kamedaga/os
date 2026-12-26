"""初期TaskをホストのCRTやlibcに依存しないCの実行ファイルとしてリンクする。"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
repo = here.parents[1]
parser = argparse.ArgumentParser()
parser.add_argument("service", type=Path)
parser.add_argument("output", type=Path)
parser.add_argument("--mode", choices=["root", "storage", "supervisor", "program"], required=True)
args = parser.parse_args()

flags = []
extra = []
if args.mode in ("root", "storage", "supervisor"):
    flags.append("-DINITIAL_SUPERVISOR")
if args.mode == "storage":
    flags.append("-DINITIAL_STORAGE")
    if os.environ.get("PACHA_BOOT_NETWORK") == "1":
        flags.append("-DINITIAL_NETWORK")
    if os.environ.get("PACHA_BOOT_INPUT") == "1":
        flags.append("-DINITIAL_INPUT")
    if os.environ.get("PACHA_BOOT_GPU") == "1":
        flags.append("-DINITIAL_GPU")
    if os.environ.get("PACHA_BOOT_PCI_SERIAL") == "1":
        flags.append("-DINITIAL_SERIAL_INPUT")
        extra.append(here / "serial_input.c")
    elif os.environ.get("PACHA_BOOT_PCI_SERIAL") == "null":
        flags.append("-DINITIAL_NULL_INPUT")
if args.mode == "root":
    flags.append("-DINITIAL_ROOT")

# Clang 18でも埋め込めるよう、ELFを隣接するC文字列に変換する。
with tempfile.TemporaryDirectory(dir=args.output.parent) as tmp:
    with args.service.open("rb") as src, (Path(tmp) / "service.inc").open("w") as inc:
        while chunk := src.read(64):
            inc.write('"' + "".join(f"\\x{byte:02x}" for byte in chunk) + '"\n')
    subprocess.run([
        os.environ.get("CAPOS_FREESTANDING_CC", "clang"),
        "-target", "x86_64-linux-musl", "-std=c11", "-ffreestanding",
        "-Oz", "-Wall", "-Wextra", "-Werror", "-mno-red-zone", "-fno-pie",
        "-fno-stack-protector", "-nostdlib", "-static", "-fuse-ld=lld",
        "-I", repo / "abi/include", "-I", repo / "musl/pachaos/include", "-I", tmp,
        *flags, *extra, here / "launch.c", here / "elf.c", here / "image.c", here / "memory.c",
        "-Wl,-T," + str(here.parent / "boot_smoke/image.ld"), "-o", args.output,
    ], check=True)
