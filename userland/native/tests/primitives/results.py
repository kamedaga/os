"""Collect validated measurements from run.py, linux.sh and compare.py --gate."""
import csv
from pathlib import Path
import re
import sys

base = Path(sys.argv[1])
writer = csv.writer(sys.stdout, lineterminator="\n")
writer.writerow(["boot", "vcpus", "os", "case", "operation", "ns"])
for boot in range(1, 4):
    for count in (1, 2, 4):
        for os in ("boot", "linux"):
            log = (base / f"{os}-{boot}-{count}.log").read_text(errors="replace")
            if "PRIMITIVES_DONE" not in log:
                raise ValueError("Incomplete boot")
            rows = re.findall(r"^NS (same|split) (\w+) (\d+)$", log, re.M)
            if len(rows) != (8 if os == "boot" else 6) * (1 if count == 1 else 2):
                raise ValueError("Incomplete native test")
            for placement, op, ns in rows:
                writer.writerow([boot, count, "pacha" if os == "boot" else os, placement, op, ns])
            if os == "boot":
                names = ["self", "wait_once", "yield", "anonymous", "stack", "deep"]
                records = [line.split()[1:] for line in log.splitlines() if line.startswith("WATCH ")]
                if len(records) != 14:
                    raise ValueError("Incomplete observer test")
                for i, (width, n, *times) in enumerate(records):
                    case = f"{width}fd_{n}" if i % 7 != 6 else f"{width}fd_after"
                    for name, ns in zip(names, times, strict=True):
                        writer.writerow([boot, count, "pacha", case, name, ns])
    for os in ("pacha", "linux"):
        log = (base / f"{os}{boot}").read_text(errors="replace")
        rows = re.findall(r"^GATE (\w+) (\d+) (\d+)$", log, re.M)
        ops = re.findall(r"^OP (\w+) (\d+)$", log, re.M)
        if len(rows) != 6 or len(ops) != 8 or "BENCH_DONE" not in log:
            raise ValueError("Incomplete CLI test")
        for name, threads, ns in rows:
            writer.writerow([boot, 2, os, f"threads_{threads}", name, ns])
        for name, ns in ops:
            writer.writerow([boot, 2, os, "cli", name, ns])
