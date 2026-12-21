"""実カーネルの管理IPC、通知、期限とFDの回収を確認する。"""
from pathlib import Path
import os
import sys

adapter = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(adapter.parent / "root"))
import build

os.environ.setdefault("CAPOS_TEST_OUT", str(build.out / "boot"))
sys.path.insert(0, str(build.musl.parent / "smoke"))
from boot import check_exit, run


def verify(log):
    check_exit(log)
    if "Kobox2 transfer passed" not in log:
        raise RuntimeError("Missing transfer result")


if __name__ == "__main__":
    elf = build.out / "transfer.elf"
    with build.lock():
        build.prepare()
        sources = ["ipc.c", "pager_native.c", "bootstrap.c", "runtime_native.c", "signal_native.c", "image_native.c"]
        build.link(adapter / "tests/transfer.c", elf, [adapter / name for name in sources])
    image = run.build(False, smoke=False, initial_elf=elf, supervisor=True)
    for cpus in (1, 2, 4):
        run.boot(*image, "max", 256, cpus=cpus, check_program=verify)
