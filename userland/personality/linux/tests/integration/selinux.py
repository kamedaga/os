"""監査モードの動作と、不正な設定で利用端を発行しないことを検査する。"""
from pathlib import Path
import os
import runpy
import shutil
import tempfile


def rejected(log):
    if "SELinux: storage policy initialization failed" not in log:
        raise RuntimeError("Storage did not report a policy error")
    for marker in ("storage policy loaded", "root: filed ready", "PID 1 ready", "User fault", "PANIC"):
        if marker in log:
            raise RuntimeError(f"Unexpected event after policy failure: {marker}")


def run_tests():
    tests = Path(__file__).resolve().parent
    repo = tests.parents[4]
    os.environ.setdefault("CAPOS_TEST_OUT", str(repo / ".artifacts/phase3-root/selinux-boot"))
    boot = runpy.run_path(str(tests / "boot.py"))
    run = boot["run"]
    disk = boot["disk"]
    image, args = boot["prepare"](permissive=True)

    def verify(log):
        boot["verify"](log, 2, permissive=True)

    run.boot(*image, "max", 1024, cpus=2, check_program=verify, extra_args=args)

    # 同じ UUID の複製で失敗要因だけを変える。元のイメージは変更しない。
    original = boot["build"].out / "linux-audit/fixture.img"
    directory = "/etc/selinux/kobox"
    cases = {
        "missing-policy": [f"rm {directory}/policy"],
        "corrupt-policy": [f"set_inode_field {directory}/policy size 7"],
        "missing-label": [f"ea_rm {directory}/enforce security.selinux"],
        "invalid-mode": [f"set_inode_field {directory}/enforce size 1"],
    }
    with tempfile.TemporaryDirectory() as temp:
        for name, edits in cases.items():
            copy = Path(temp) / f"{name}.img"
            shutil.copyfile(original, copy)
            disk.edit_ext4(copy, edits)
            run.boot(*image, "max", 1024, check_program=rejected, extra_args=disk.arguments(copy))
            print(f"{name} rejected")


if __name__ == "__main__":
    run_tests()
