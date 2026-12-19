"""Finite model of one armed wait. Each event is one serialized transition."""
from itertools import permutations


def run(order, fault=None):
    # One pinned table, one FD, same object before and after replacement.
    generation = 1
    cpu = "running"
    winner = None
    enqueues = 0
    pending = False
    for event in order:
        if event == "park":
            if winner is None:
                cpu = "saving"
            continue
        if event == "saved":
            if cpu == "saving":
                cpu = "ready" if pending else "asleep"
                enqueues += int(pending)
            continue
        if event == "replace":
            generation += 1
            continue
        if event == "irq" and generation != 1 and fault != "ignore_generation":
            continue
        if winner is not None and fault != "double_complete":
            continue
        if winner is not None:
            return "double completion"
        if event == "irq" and generation != 1:
            return "stale IRQ"
        winner = event
        if cpu == "saving":
            if fault == "early_enqueue":
                return "CPU still owns context"
            pending = fault != "lose_wake"
        elif cpu == "asleep":
            enqueues += 1
            cpu = "ready"
    if cpu not in ("ready", "running") or enqueues != int(cpu == "ready"):
        return "lost or duplicate wake"
    if winner is None:
        return "missing completion"


orders = [p for p in permutations(("park", "saved", "replace", "cancel", "irq", "timeout"))
          if p.index("park") < p.index("saved") and p.index("replace") < p.index("cancel")]
for order in orders:
    if problem := run(order):
        raise SystemExit((problem, order))
print(len(orders), "serialized orders passed")
for fault in ("ignore_generation", "double_complete", "early_enqueue", "lose_wake"):
    witness = next((p for p in orders if run(p, fault)), None)
    if not witness:
        raise SystemExit(f"missed {fault}")
    print(fault, "detected:", *witness)
