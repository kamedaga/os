"""旧FD実装の抜粋とシステムコール一覧をPhase 0の設計と照合する。"""
from pathlib import Path
from collections import Counter
import re
import subprocess

root = Path(__file__).resolve().parents[2]
baseline = "2bdbef7959dad98881321167a419bbe75c7d68ad"


def original(file):
    # 固定の行番号は削除前のツリーを参照する。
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


# 2bdbef79における半開区間。共通関数は呼出側と同じ区分に含める。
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
structure = (root / "pacha_docs/kernel-structure.md").read_text()


def check_abi(spec, history):
    abi = spec.split('id="abi">', 1)[1]
    entries = re.findall(r"^\| (\d+) \| `(\w+)` \|", abi, re.M)
    headings = re.findall(r"^#### (\d+)　(\w+)$", abi, re.M)
    if not entries or entries != headings or len({name for _, name in entries}) != len(entries):
        raise ValueError("entry list and operation headings must match and be unique")
    errors = re.findall(r"^\| −(\d+) \| ([A-Z_]+) \|", abi, re.M)
    if not errors or len({name for _, name in errors}) != len(errors):
        raise ValueError("missing or duplicate error")
    for rows in [entries, errors]:
        if [int(n) for n, _ in rows] != list(range(1, len(rows) + 1)):
            raise ValueError("non-contiguous entry or error numbers")
    rights = set(re.findall(r"\b[A-Z_]+\b", abi.split("#### 権限の読み方")[1].split("### 6.2")[0]))
    rights.update(("自分", "不要", "保有"))
    public = root / "abi/include/pacha"
    manifest = (public / "calls.def").read_text()
    groups = re.findall(r"^PACHA_GROUP\((\w+), (\d+)\)$", manifest, re.M)
    if groups != [(name.upper(), n) for n, name in entries]:
        raise ValueError("shared header and design disagree on entry numbers")
    codes = re.findall(r"PACHA_(\w+) = -(\d+)", (public / "base.h").read_text())
    if codes != [("IO_ERROR" if name == "IO" else name, n) for n, name in errors]:
        raise ValueError("shared header and design disagree on status codes")
    declared = re.findall(
        r"^PACHA_OP\((\w+), (\w+), (\d+), \w+, (\w+), \w+, \w+\)$", manifest, re.M)
    expected_calls = []
    operations = set()
    for n, group in entries:
        section = abi.split(f"#### {n}　{group}\n")[1].split("\n#### ")[0]
        rows = [line for line in section.splitlines() if line.startswith("| ") and not line.startswith("| 操作 |")]
        if not rows:
            raise ValueError(f"empty group {group}")
        for number, line in enumerate(rows, 1):
            op, args, right, cost, effect, error, wait = line[2:-2].split(" | ")
            match = re.fullmatch(r"(\d+) `(\w+\.\w+)`", op)
            if not match or int(match[1]) != number or match[2].split(".")[0] != group:
                raise ValueError(f"bad operation number or group: {op}")
            if match[2] in operations or right not in rights or error not in dict(errors).values():
                raise ValueError(f"duplicate operation or unknown right/error: {line}")
            if "→" not in args or not cost or not effect or wait not in ("可", "無"):
                raise ValueError(f"incomplete operation: {line}")
            expected_calls.append((group.upper(), match[2].split(".")[1].upper(), str(number),
                                   "NONE" if right in ("不要", "自分", "保有") else right))
            operations.add(match[2])
    if declared != expected_calls:
        raise ValueError("shared header and design disagree on operation order or rights")

    # 旧システムコール名との対応は移行表だけで検査する。
    comparison = history.split("## 旧機能の確認表")[1]
    mapped = Counter()
    for old, target in re.findall(r"^\| `([\w ]+)` \| (.+) \|$", comparison, re.M):
        mapped.update(old.split())
        if target.startswith("userland"):
            continue
        if target.split()[0].strip("`") not in operations:
            raise ValueError(f"unknown destination: {target}")
    expected = Counter(names)
    if mapped != expected:
        raise ValueError(f"missing {expected-mapped}, extra {mapped-expected}")
    return len(entries), len(operations)


entries, operations = check_abi(structure, doc)
print(f"{entries} entries, {operations} operations, {len(names)} historical operations accounted for")
