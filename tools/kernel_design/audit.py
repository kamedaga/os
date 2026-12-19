"""Reproduce the FD sample and check coverage of the proposed native entry points."""
from pathlib import Path
from collections import Counter
import re
import subprocess

root = Path(__file__).resolve().parents[2]
baseline = "2bdbef7959dad98881321167a419bbe75c7d68ad"


def original(file):
    # The fixed line ranges refer to the pre-rewrite tree, even after deletion.
    return subprocess.check_output(
        ["git", "show", f"{baseline}:kernel/src/{file}"], cwd=root, text=True
    )


def count(file, sections):
    lines = original(file).splitlines()
    result = Counter()
    for first, end, category in sections:
        block = "\n".join(lines[first - 1:end - 1])
        block = re.sub(r'^test .*?^\}', '', block, flags=re.M | re.S)
        result[category] += sum(bool(s.strip()) and not s.lstrip().startswith("//")
                                for s in block.splitlines())
    return result


# Half-open source ranges at 2bdbef79. Shared helpers stay with their callers.
state = count("state/fd.zig", [
    (1, 125, "other"), (125, 136, "slots"), (136, 668, "other"),
    (668, 692, "slots"), (692, 750, "other"), (750, 928, "event/timer"),
    (928, 1055, "wait"), (1055, 1086, "slots"), (1086, 1371, "other"),
    (1371, 1410, "event/timer"), (1410, 1439, "other"),
    (1439, 1646, "slots"), (1646, 2282, "wait"), (2282, 2372, "other"),
    (2372, 2423, "slots"), (2423, 10000, "other")])
calls = count("syscall/fd.zig", [
    (1, 149, "other"), (149, 336, "wait"), (336, 643, "io"),
    (643, 1140, "wait"), (1140, 1251, "event/timer/pipe"),
    (1251, 2118, "vm"), (2118, 2402, "other"), (2402, 2445, "vm"),
    (2445, 2759, "dispatch")])
for label, counts in [("state", state), ("syscall", calls),
                      ("types", count("state/types.zig", [(449, 564, "entry/table")]))]:
    print(label, counts.total(), dict(counts))

numbers = original("syscall/numbers.zig").split("pub const syscall_last:")[0]
names = re.findall(r"^pub const syscall_(\w+):", numbers, re.M)
doc = (root / "pacha_docs/kernel-redesign.md").read_text()
groups = re.findall(r"^\| `(\w+)` \| ([a-z0-9_ ]+) \|$", doc, re.M)
mapped = Counter(name for _, words in groups for name in words.split())
if mapped != Counter(names) or len(groups) != len(dict(groups)):
    raise SystemExit(f"missing {Counter(names)-mapped}, extra {mapped-Counter(names)} or duplicate entry")
print(len(names), "operations covered by", len(groups), "proposed entries")
