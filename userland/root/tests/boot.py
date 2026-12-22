"""障害を起こすサービスを異なる配線で起動し、最後のページ回収まで見る。"""
import os
from pathlib import Path
import re
import sys

tests = Path(__file__).resolve().parent
repo = tests.parents[2]
os.environ.setdefault("CAPOS_TEST_OUT", str(repo / ".artifacts/phase3-root/boot"))
sys.path.insert(0, str(repo / "kernel/tests/boot"))
import run


def verify(log, profile):
    def check(ok, description):
        if not ok:
            raise RuntimeError(f"{profile}: {description}\n{log[-1800:]}")

    start = re.search(r"Memory: (\d+) free pages", log)
    end = re.search(r"User tasks finished, free pages=(\d+)", log)
    check(start and end and start[1] == end[1], "page leak")
    check("root: stopped, all service FDs released" in log, "missing shutdown")
    for text in ("PANIC", "User fault", "fixture error", "failed"):
        check(text not in log, text)
    # 別CPUで終了した試験Threadの通知が、rootの出力の途中に挟まる場合がある。
    # 障害とページ回収は生のログで検査し、既知の終了通知だけを取り除いて照合する。
    log = re.sub(r"\[\d+\.\d+\] Thread \d+ exited result=(?:37|42)\n", "", log)
    if profile == "recovery":
        for marker in ("provider ready", "client ready", "provider exited (37)",
                       "client stopping", "leaf stopping", "fixture: rpc passed"):
            check(log.count(marker) == 2, marker)
        check(log.count("independent starting") == 1, "unrelated restart")
        check("provider disabled" in log, "restart limit")
        check(log.index("leaf stopping") < log.index("client stopping"), "stop order")
        check(log.index("provider ready") < log.index("client starting"), "start order")
    else:
        check(log.count("early exited (42)") == 2 and "early disabled" in log, "early exit")
        check("silent ready timeout" in log and "silent disabled" in log, "deadline")
        check("invalid_cpu launch error" in log, "invalid CPU")
        check("fixture: rpc passed" in log and "reader ready" in log, "log RPC")


if __name__ == "__main__":
    for name in ("faults", "recovery"):
        image = run.build(False, smoke=False, profile=tests / (name + ".toml"))
        for cpus in (1, 2, 4):
            run.boot(*image, "max", 256, cpus=cpus, check_program=lambda log: verify(log, name))
