"""圧縮した木で仮想アドレスの対応を表す。"""
from dataclasses import dataclass, replace
from random import Random

from memory_models import Entry, FANOUT, NONE, READ, RW, WINDOW, Page, Tree

GIB = FANOUT**2  # 以下は4 KiB単位のページ数


def first_fit(tree, start, end, length, alignment=1):
    """整列条件を満たす最初の空きと、親リンクを含む要素の参照回数を返す。"""
    if not (0 <= start < end <= WINDOW and length > 0 and alignment > 0):
        raise ValueError
    probes = 0

    def blocks(table, base, span):
        nonlocal probes
        first = max(0, (start - base) // span)
        last = min(FANOUT, (end - base + span - 1) // span)
        for k in range(first, last):
            probes += 1
            lo = base + k * span
            item = table.get(k)
            if isinstance(item, dict):
                yield from blocks(item, lo, span // FANOUT)
            else:
                yield item is None, min(end, lo + span)

    def align(v):
        return (v + alignment - 1) // alignment * alignment

    candidate = align(start)
    for free, limit in blocks(tree.root, 0, GIB):
        if not free:
            candidate = align(limit)
        elif candidate + length <= limit:
            return candidate, probes
    return None, probes


@dataclass(frozen=True)
class Source:
    # 木を展開しても、各写像の記述子は一つのまま保持する。
    token: int
    base: int
    offset: int
    shared: bool
    ceiling: int
    file: dict | None


@dataclass(frozen=True)
class Leaf(Entry):
    source: Source | None = None


class Space:
    def __init__(self):
        self.tree = Tree(compressed=True)

    def attach(self, lo, hi, src, prot=RW):
        if prot & ~src.ceiling:
            raise PermissionError
        if first_fit(self.tree, lo, hi, hi - lo)[0] != lo:
            raise ValueError("overlap")
        self.tree.change(lo, hi, lambda _: Leaf(prot, None, src))

    def protect(self, lo, hi, prot):
        # 試験では作業用の複製に要求全体を適用し、失敗時に元の状態が残ることを確かめる。
        def update(e):
            if e is None:
                raise ValueError("hole")
            if prot & ~e.source.ceiling:
                raise PermissionError
            return replace(e, prot=prot)

        draft = self.tree.clone()
        draft.change(lo, hi, update)
        self.tree = draft

    def fork(self):
        child = Space()
        child.tree = self.tree.clone()
        return child

    def read(self, vpn):
        e = self.tree.get(vpn)
        if e is None or not e.prot & READ:
            raise PermissionError
        if e.page is not None:
            return e.page.value
        s = e.source
        return 0 if s.file is None else s.file[s.offset + vpn - s.base]

    def write(self, vpn, value):
        e = self.tree.get(vpn)
        if e is None or e.prot != RW:
            raise PermissionError
        s = e.source
        if s.shared:
            s.file[s.offset + vpn - s.base] = value
        else:
            self.tree.change(vpn, vpn + 1, lambda old: replace(old, page=Page(value)))


def check_search():
    tree = Tree(compressed=True)
    tree.change(0, GIB, lambda _: Entry(NONE))
    assert first_fit(tree, 0, 2 * GIB, GIB) == (GIB, 2)
    tree.change(GIB - 2, GIB, lambda _: None)
    assert first_fit(tree, 0, 2 * GIB, 4, 2)[0] == GIB - 2
    assert first_fit(tree, 0, 2 * GIB, 4, 4)[0] == GIB
    fragmented = Tree(compressed=True)
    for vpn in range(0, GIB, FANOUT):
        fragmented.change(vpn, vpn + 1, lambda _: Entry(NONE))
    gap, count = first_fit(fragmented, 0, 2 * GIB, FANOUT)
    assert gap == GIB - FANOUT + 1
    print("fragmented: first 2 MiB gap begins at page", gap, "probes", count)
    rng = Random(42)
    base = GIB - 512
    used = [rng.randrange(4) == 0 for _ in range(1024)]
    tree = Tree(compressed=True)
    for i, occupied in enumerate(used):
        if occupied:
            tree.change(base + i, base + i + 1, lambda _: Entry(NONE))
    for _ in range(500):
        a, b = sorted(rng.sample(range(len(used) + 1), 2))
        n, alignment = rng.randint(1, 32), 1 << rng.randrange(6)
        expected = next((base + i for i in range(a, b - n + 1)
                         if (base + i) % alignment == 0 and not any(used[i:i+n])), None)
        assert first_fit(tree, base + a, base + b, n, alignment)[0] == expected
    print("500 first-fit comparisons passed")


def check_mappings():
    parent = Space()
    data = {41: 1, 41 + FANOUT: 2, 41 + GIB - 1: 3}
    private = Source(1, 0, 41, False, RW, data)
    parent.attach(0, GIB, private)
    parent.protect(FANOUT, FANOUT + 1, READ)
    assert parent.tree.table_count() == 3
    assert [parent.read(v) for v in (0, FANOUT, GIB - 1)] == [1, 2, 3]
    parent.protect(FANOUT, FANOUT + 1, RW)
    assert parent.tree.table_count() == 1
    parent.write(FANOUT, 4)
    parent.protect(FANOUT, FANOUT + 1, READ)
    parent.attach(GIB, GIB + 1, Source(2, GIB, 41, True, RW, data))
    child = parent.fork()
    child.protect(FANOUT, FANOUT + 1, RW)
    child.write(FANOUT, 5)
    assert (parent.read(FANOUT), child.read(FANOUT), data[41 + FANOUT]) == (4, 5, 2)
    child.write(GIB, 6)
    assert parent.read(GIB) == 6
    child.protect(FANOUT, FANOUT + 1, NONE)
    assert first_fit(child.tree, FANOUT, FANOUT + 1, 1)[0] is None
    child.protect(FANOUT, FANOUT + 1, READ)
    assert child.read(FANOUT) == 5
    child.attach(GIB + 1, GIB + 2, Source(3, GIB + 1, 41, False, READ, data), READ)
    child.protect(GIB, GIB + 1, READ)
    try:
        child.protect(GIB, GIB + 2, RW)
    except PermissionError:
        assert child.tree.get(GIB).prot == READ
    else:
        raise AssertionError("ceiling bypass")
    # 番地、オフセット、ファイルが同じでも、再写像後は別の割当になる。
    request = child.tree.get(GIB + 1).source
    child.tree.change(GIB + 1, GIB + 2, lambda _: None)
    child.attach(GIB + 1, GIB + 2, replace(request, token=4), READ)
    assert child.tree.get(GIB + 1).source.token != request.token
    print("split, merge, private fork, shared write, NONE, ceiling and remap passed")


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("run without -O")
    check_search()
    check_mappings()
