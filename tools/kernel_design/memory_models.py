"""私有匿名メモリの三つの表現をホスト上で比較する。

仮想ページ番号の基準は512 GiB境界にそろえた領域の先頭。
不変のPageを共有することで、実メモリを確保せずに物理ページの共有を表す。
"""
from dataclasses import dataclass
from bisect import bisect_right
from random import Random

FANOUT = 512
KINDS = ("flat", "compressed", "ranges")
WINDOW = FANOUT ** 3
NONE, READ, RW = 0, 1, 3


@dataclass(frozen=True)
class Page:
    value: int


@dataclass(frozen=True)
class Entry:
    prot: int
    page: Page | None = None


class Tree:
    """表の1ページを一つの辞書で表し、Pythonの使用量とは別に表のページ数を数える。"""
    def __init__(self, compressed=False):
        self.compressed = compressed
        self.root = {}
        self.stores = 0

    def get(self, vpn):
        table = self.root
        for span in (FANOUT**2, FANOUT, 1):
            item = table.get(vpn // span % FANOUT)
            if not isinstance(item, dict):
                return item
            table = item
        raise AssertionError("unexpected fourth level")

    def change(self, start, end, fn, *, existing_only=False):
        def visit(table, lo, hi, span):
            for key in range(lo // span, (hi - 1) // span + 1):
                left = max(lo - key * span, 0)
                right = min(hi - key * span, span)
                old = table.get(key)
                if existing_only and old is None:
                    continue
                if span == 1 or (self.compressed and left == 0 and right == span
                                 and not isinstance(old, dict)):
                    new = fn(old)
                else:
                    if isinstance(old, dict):
                        new = old
                    else:
                        new = {} if old is None else dict.fromkeys(range(FANOUT), old)
                        self.stores += len(new)
                    visit(new, left, right, span // FANOUT)
                    if not new:
                        new = None
                    elif self.compressed and len(new) == FANOUT:
                        first = new[0]
                        if (isinstance(first, Entry) and first.page is None
                                and all(v == first for v in new.values())):
                            new = first
                if new is old:
                    continue
                if new is None:
                    del table[key]
                else:
                    table[key] = new
                self.stores += 1
        visit(self.root, start, end, FANOUT**2)

    def clone(self):
        out = Tree(self.compressed)

        def copy_table(table):
            out.stores += len(table)
            return {k: copy_table(v) if isinstance(v, dict) else v for k, v in table.items()}
        out.root = copy_table(self.root)
        return out

    def table_count(self):
        def count(table):
            return 1 + sum(count(v) for v in table.values() if isinstance(v, dict))
        return count(self.root) if self.root else 0


class Model:
    def __init__(self, kind):
        self.kind = kind
        self.tree = Tree(kind == "compressed")
        self.ranges = []
        self.edits = 0

    def fork(self):
        child = Model(self.kind)
        child.tree = self.tree.clone()
        child.ranges = self.ranges.copy()
        child.edits = len(child.ranges)
        return child

    def replace_range(self, lo, hi, prot):
        parts = []
        for a, b, p in self.ranges:
            if b <= lo or a >= hi:
                parts.append((a, b, p))
            else:
                if a < lo:
                    parts.append((a, lo, p))
                if b > hi:
                    parts.append((hi, b, p))
        if prot is not None:
            parts.append((lo, hi, prot))
        merged = []
        for a, b, p in sorted(parts):
            if merged and merged[-1][1:] == (a, p):
                merged[-1] = (merged[-1][0], b, p)
            else:
                merged.append((a, b, p))
        self.edits += len(set(merged) ^ set(self.ranges))
        self.ranges = merged

    def lookup(self, vpn):
        entry = self.tree.get(vpn)
        if self.kind != "ranges":
            return entry
        i = bisect_right(self.ranges, vpn, key=lambda r: r[0]) - 1
        if i < 0 or self.ranges[i][1] <= vpn:
            assert entry is None
            return None
        prot = self.ranges[i][2]
        if entry:
            assert entry.prot == prot
        return entry or Entry(prot)

    def reserve(self, lo, hi):
        # 試験では予約範囲を重ねず、写像済みの範囲だけ保護属性を変更する。
        assert 0 <= lo < hi <= WINDOW
        if self.kind == "ranges":
            self.replace_range(lo, hi, RW)
        else:
            self.tree.change(lo, hi, lambda _: Entry(RW))

    def unmap(self, lo, hi):
        if self.kind == "ranges":
            self.replace_range(lo, hi, None)
        self.tree.change(lo, hi, lambda _: None, existing_only=True)

    def protect(self, lo, hi, prot):
        if self.kind == "ranges":
            self.replace_range(lo, hi, prot)
        self.tree.change(lo, hi, lambda e: Entry(prot, e.page), existing_only=True)

    def read(self, vpn):
        entry = self.lookup(vpn)
        if not entry or not entry.prot & READ:
            raise PermissionError
        return entry.page.value if entry.page else 0

    def write(self, vpn, value, *, oom=False):
        entry = self.lookup(vpn)
        if not entry or entry.prot != RW:
            raise PermissionError
        if oom:
            raise MemoryError
        self.tree.change(vpn, vpn + 1, lambda _: Entry(RW, Page(value)))

    def stats(self):
        result = (self.tree.table_count(), len(self.ranges), self.tree.stores, self.edits)
        self.tree.stores = self.edits = 0
        return result


def cases(kind):
    model = Model(kind)
    size = FANOUT**2  # 1 GiB
    mid = size // 2
    model.reserve(0, size)
    yield "reserve", model.stats()
    model.protect(mid, mid + 1, READ)
    yield "protect untouched", model.stats()
    model.protect(mid, mid + 1, RW)
    yield "restore", model.stats()
    for vpn in (0, mid, size - 1):
        model.write(vpn, 1)
    yield "three writes", model.stats()
    model.protect(mid, mid + 1, READ)
    yield "protect resident", model.stats()
    child = model.fork()
    yield "fork child", child.stats()
    assert child.lookup(mid).page is model.lookup(mid).page
    child.protect(mid, mid + 1, RW)
    child.write(mid, 2)
    assert child.read(mid) == 2 and model.read(mid) == 1
    yield "child restore + COW", child.stats()
    child.protect(mid, mid + 1, NONE)
    try:
        child.read(mid)
    except PermissionError:
        pass
    else:
        raise AssertionError("PROT_NONE read")
    child.protect(mid, mid + 1, RW)
    assert child.read(mid) == 2
    child.unmap(mid, mid + 1)
    child.reserve(mid, mid + 1)
    assert child.read(mid) == 0 and model.read(mid) == 1
    fragmented = Model(kind)
    fragmented.reserve(0, FANOUT)
    for vpn in range(0, FANOUT, 2):
        fragmented.protect(vpn, vpn + 1, READ)
    yield "alternating 2 MiB", fragmented.stats()


def differential(seed, steps):
    """子の書込み後の親も含め、ページごとに独立に保持した期待値と照合する。"""
    rng = Random(seed)
    width = 32
    base = FANOUT**2 - width // 2  # PTとPDの両方の境界をまたぐ
    spaces = [([Model(kind) for kind in KINDS], [None] * width)]
    for step in range(steps):
        models, expected = rng.choice(spaces)
        i = rng.randrange(width)
        vpn = base + i
        op = rng.choice(("write", "protect", "unmap", "fork", "oom"))
        if expected[i] is None:
            for m in models:
                m.reserve(vpn, vpn + 1)
            expected[i] = (RW, 0)
        elif op == "fork" and len(spaces) < 5:
            spaces.append(([m.fork() for m in models], expected.copy()))
        elif op == "unmap":
            for m in models:
                m.unmap(vpn, vpn + 1)
            expected[i] = None
        elif op == "protect":
            prot = rng.choice((NONE, READ, RW))
            end = i + 1
            while end < width and expected[end] and rng.randrange(2):
                end += 1
            for m in models:
                m.protect(vpn, base + end, prot)
            for j in range(i, end):
                expected[j] = (prot, expected[j][1])
        else:
            error = PermissionError if expected[i][0] != RW else MemoryError if op == "oom" else None
            for m in models:
                try:
                    m.write(vpn, step + 1, oom=op == "oom")
                except (PermissionError, MemoryError) as exc:
                    assert type(exc) is error
                else:
                    assert error is None
            if error is None:
                expected[i] = (RW, step + 1)
        for group, oracle in spaces:
            for m in group:
                for j, target in enumerate(oracle):
                    e = m.lookup(base + j)
                    got = None if e is None else (e.prot, e.page.value if e.page else 0)
                    assert got == target, (seed, step, m.kind, j, got, target)


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("run without -O to enable validation")
    print("layout       operation              tables ranges entry_stores range_edits")
    for kind in KINDS:
        for name, stats in cases(kind):
            print(f"{kind:12} {name:22}", *stats)
    for seed in range(4):
        differential(seed, 500)
    print("4 x 500 differential steps passed")
