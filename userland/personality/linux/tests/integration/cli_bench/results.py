"""Extract validated guest timings from linux1, pacha1, ... into a portable CSV."""
import csv
from pathlib import Path
import re
import sys

directory = Path(sys.argv[1])
commands = [line.split("\t")[0] for line in Path(__file__).with_name("workloads").read_text().splitlines()]
probes = ["stat1000", "open500", "read4k", "read64k", "fork20", "cpu"]
expected = [(name, i) for name in commands for i in range(2)]
expected += [(name, i) for i in range(3) for name in probes]
writer = csv.writer(sys.stdout, lineterminator="\n")
writer.writerow(["boot", "os", "test", "pass", "ns", "read_calls"])
for boot in range(1, int(sys.argv[2]) + 1):
    for os in ("linux", "pacha"):
        path = directory / f"{os}{boot}"
        log = path.read_text(errors="replace")
        rows = re.findall(r"^(?:RESULT|PROBE) (\w+) (\d+) (\d+)$", log, re.M)
        calls = re.findall(r"^READ_CALLS (\d+)$", log, re.M)
        if ("BENCH_DONE" not in log or (os == "linux" and "LINUX_EXIT 0" not in log)
                or len(calls) != 3 or [(name, int(i)) for name, i, _ in rows] != expected):
            raise ValueError(f"incomplete results in {path}")
        for name, i, ns in rows:
            writer.writerow([boot, os, name, i, ns, calls[int(i)] if name == "read64k" else ""])
