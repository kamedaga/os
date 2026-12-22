"""既存の対話イメージを起動し、ホストからプロンプトが見えるまでを計る。"""
import argparse
import os
from pathlib import Path
import select
import signal
import statistics
import subprocess
import sys
import time


# 初期化完了の通知と、PTY から文字が実際に出た時刻を区別する。
MARKERS = (
    b"Starting QEMU (",
    b"Welcome to the PachaOS Microkernel!",
    b"Starting the initial task",
    b"[storage_boot] loaded /sbin/root.elf",
    b"root: filed ready",
    b"root: termd starting",
    b"root: termd ready",
    b"Desktop terminal ready",
    b"~ $ ",
)


def measure():
    command = [sys.executable, "-Bu", Path(__file__).with_name("console.py"), "--reuse"]
    log = bytearray()
    times = []
    deadline = time.monotonic() + 120
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
        try:
            while len(times) < len(MARKERS):
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not select.select([proc.stdout], [], [], remaining)[0]:
                    raise RuntimeError(f"Timed out waiting for {MARKERS[len(times)]!r}")
                data = os.read(proc.stdout.fileno(), 16384)
                now = time.monotonic()
                if not data:
                    raise RuntimeError(f"Console exited before {MARKERS[len(times)]!r}")
                log.extend(data)
                # console.py はログをまとめて転送する。同じ塊には同じ時刻を使う。
                while len(times) < len(MARKERS) and MARKERS[len(times)] in log:
                    times.append(now)
            rest, _ = proc.communicate(b"\x1dq", timeout=60)
            log.extend(rest)
            if proc.returncode or b"User tasks finished" not in log:
                raise RuntimeError("Incomplete console shutdown")
        except BaseException:
            sys.stderr.buffer.write(log[-2048:])
            if proc.poll() is None:
                proc.send_signal(signal.SIGINT)
            raise
    launch, kernel, initial, root, filed, starting, termd, shells, prompt = times
    return {
        "QEMU to prompt": prompt - launch,
        "QEMU to kernel": kernel - launch,
        "Kernel to prompt": prompt - kernel,
        "Kernel to initial task": initial - kernel,
        "Storage boot": root - initial,
        "Root to FileD ready": filed - root,
        "FileD ready to termd start": starting - filed,
        "termd initialization": termd - starting,
        "Remaining session startup": shells - termd,
        "PTY output": prompt - shells,
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=int, default=5)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    samples = [measure() for _ in range(args.runs)]
    print(f"{'Host elapsed (ms)':30} {'median':>7} {'min':>7} {'max':>7}")
    for stage in samples[0]:
        values = [1000 * sample[stage] for sample in samples]
        print(f"{stage:30} {statistics.median(values):7.0f} {min(values):7.0f} {max(values):7.0f}")
