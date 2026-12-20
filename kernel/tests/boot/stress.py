#!/usr/bin/env python3
"""同一起動中にTaskを入れ替え、CPUごとの通信順と全CPUの合計、終了後の資源を照合する。"""
import argparse
import time

import run


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--rounds", type=int, default=4096)
    parser.add_argument("--cpus", type=int, nargs="+", default=[1, 2, 4, 8])
    opts = parser.parse_args()
    if not 0 < opts.rounds < 2**32 or not all(1 <= n <= 8 for n in opts.cpus):
        parser.error("Expected 1..8 CPUs and a positive 32-bit round count")
    image = run.build(False, rounds=opts.rounds)
    for n in opts.cpus:
        start = time.monotonic()
        run.boot(*image, "max", 256, cpus=n, rounds=opts.rounds)
        print(f"{n * opts.rounds} round trips, elapsed {time.monotonic() - start:.1f}s", flush=True)


if __name__ == "__main__":
    main()
