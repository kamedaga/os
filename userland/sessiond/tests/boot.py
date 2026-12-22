"""管理IPCによる生成と個別停止、管理者ごとの強制回収を検査する。"""
from pathlib import Path
import re
import os
import runpy
from unittest.mock import patch
import sys

tests = Path(__file__).resolve().parent
repo = tests.parents[2]
sys.path.insert(0, str(repo / "kernel/tests/boot"))
import run


def check_release(log):
    start = re.search(r"Memory: (\d+) free pages", log)
    end = re.search(r"User tasks finished, free pages=(\d+)", log)
    if (not start or not end or start[1] != end[1] or "all service FDs released" not in log
            or "User fault" in log or "PANIC" in log):
        raise RuntimeError(log[-3000:])


def verify_recovery(log):
    check_release(log)
    if (log.count("root: sessiond exited (71)") != 2 or log.count("beta PID 1 ready") != 2
            or "root: sessiond disabled" not in log or "second session still running" in log):
        raise RuntimeError(log[-3000:])


def verify(log):
    check_release(log)
    markers = ("manager: denied capability requests passed", "alpha workload exited (37)", "second session still running",
               "beta workload exited (-8)", "silent ready timeout", "manager: dynamic sessions passed",
               "manager: private service isolation passed",
               "root: sessiond stopping", "root: stopped, all service FDs released")
    if (any(m not in log for m in markers)
            or log.count("exhausted failed (-4)") != 2 or log.count("beta PID 1 ready") != 2
            or log.count(" terminated") != 7 or "manager failed" in log or "User fault" in log):
        raise RuntimeError(log[-3000:])


if __name__ == "__main__":
    builder = runpy.run_path(str(tests.parent / "build.py"))
    native = builder["native"]
    with native.lock():
        native.prepare()
        builder["link"](builder["parse"](tests / "profiles.toml"), native.out / "sessiond.elf")
        with patch.dict(os.environ, PACHAOS_MUSL_EXTRA_LINK_FLAGS="-Wl,--wrap=pacha_sys_io_read"):
            builder["link_manager"](native.out / "sessiond-crash.elf", [tests / "crash.c"])
    image = run.build(False, smoke=False, profile=tests / "sessions.toml")
    for count in (1, 2, 4):
        run.boot(*image, "max", 256, cpus=count, check_program=verify)
    image = run.build(False, smoke=False, profile=tests / "recovery.toml")
    run.boot(*image, "max", 256, cpus=4, check_program=verify_recovery)
