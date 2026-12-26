"""一般ユーザーでソースを書き、ゲスト内でコンパイル、リンク、実行する。"""
import argparse
import time

from login_test import enter_desktop, leave_desktop, run, shell


def compile_and_run(expect, send, log, benchmark=False):
    enter_desktop(expect, send)
    shell(expect, send, b"""echo '#include <stdio.h>' > hello.c""")
    shell(expect, send, b"""echo 'int main(void) { puts("Hello from PachaOS"); }' >> hello.c""")
    if benchmark:
        # --version でも共有ライブラリが読み込まれるため、初回の計測を先に行う。
        for label in ("first", "repeat"):
            start = time.monotonic()
            send(b"clang hello.c -o hello; echo ret=$?\n")
            expect(b"\nret=0\r")
            elapsed = time.monotonic() - start
            expect(b"~ $ ")
            shell(expect, send, b"./hello", b"\nHello from PachaOS\r")
            print(f"clang hello.c -o hello ({label}) {elapsed:.3f} s")
    shell(expect, send, b"clang --version", b"clang version", b"Target: x86_64-alpine-linux-musl")
    shell(expect, send, b"clang -O2 -Wall -Werror hello.c -o hello && ./hello", b"\nHello from PachaOS\r")
    leave_desktop(expect, send)


def benchmark(expect, send, log):
    compile_and_run(expect, send, log, benchmark=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--benchmark", action="store_true", help="初回と再実行を計測する")
    args = parser.parse_args()
    run(benchmark if args.benchmark else compile_and_run, "--clang")
