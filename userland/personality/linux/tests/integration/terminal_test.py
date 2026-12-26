"""ビルド済みの対話イメージを使い、DesktopとCapsuleまたは二つのLinux PTYの寿命を検査する。"""
from pathlib import Path
import os
import re
import select
import subprocess
import sys
import time


def desktop(expect, send, log):
    expect(b"Desktop terminal ready")
    expect(b"~ $ ")
    if log.count(b"[termd] Run /sbin/init as init process") != 1:
        raise RuntimeError("Expected a single PTY core")

    def shell(line, *markers, absent=()):
        start = len(log)
        send(line.encode() + b"\n")
        for marker in markers:
            expect(marker.encode())
        expect(b"~ $ ")
        for forbidden in absent:
            if forbidden.encode() in log[start:]:
                raise RuntimeError(f"Unexpected {forbidden!r} in {line!r}")

    # 同じディレクトリの二つの公開先と、環境内だけで共有される一時領域。
    shell("capsule create -c /workspace.yaml")
    shell("capsule exec workspace /bin/isolation hidden", "SELinux Capsule isolation passed")
    shell("capsule run --filed=none /bin/isolation hidden", "SELinux Capsule isolation passed")
    shell("capsule exec --fd=3 workspace /bin/sh -c 'cat <&3' 3</hello", "Hello from PachaOS!")
    shell("capsule exec --fd=3 workspace /bin/true 3</", "Operation not permitted")
    shell("capsule exec --fd=3 workspace /bin/true", "Bad file descriptor")
    shell("capsule exec workspace /bin/mounts verify-nosuid",
          "Linux nosuid passed", "Mount namespace operations passed")
    shell("capsule exec workspace /bin/cat /tmp/local", "\ntemporary")
    shell("busybox ln -s /bin/echo /scratch/echo")
    shell("capsule exec workspace /work/echo CHILD_PATH", "\nCHILD_PATH\r")
    shell("capsule exec workspace /bin/capsule run /bin/cat /hello",
          "can't open '/hello': No such file or directory")
    shell("capsule exec workspace /bin/capsule run /bin/cat /view/allowed", "\nvisible")
    shell("capsule create -c /workspace.yaml peer")
    shell("capsule exec peer /bin/cat /tmp/local", "can't open '/tmp/local': No such file or directory")
    shell("capsule exec peer /bin/cat /view/allowed", "\nvisible")
    shell("capsule destroy peer")
    shell("capsule destroy workspace")
    shell("capsule run --fd=4 -c /workspace.yaml /bin/sh -c 'echo delegated >&4' 4>/scratch/output")
    shell("cat /scratch/output", "\ndelegated\r")
    shell("capsule run -c /workspace.yaml /bin/cat /tmp/local",
          "can't open '/tmp/local': No such file or directory")
    shell("cat /scratch/allowed", "\nvisible")
    shell("capsule run -c /overlay.yaml /bin/cat /scratch/allowed", "\nvisible")
    shell("capsule run -c /overlay.yaml /bin/sh -c 'echo private >/scratch/allowed; cat /scratch/allowed'",
          "\nprivate\r")
    shell("cat /scratch/allowed", "\nvisible", absent=("private",))

    # 構築に失敗した環境を公開せず、次の要求も処理できること。
    shell("echo 'services: {filed: {mode: sandbox, policy: {root: {bind: /missing}}}}' >/scratch/badmount.yaml")
    shell("capsule create -c /scratch/badmount.yaml invalid", "No such file or directory")
    shell("capsule inspect invalid", "No such file or directory")
    shell("capsule create --filed=none empty")
    shell("capsule exec --fd=3 empty /bin/true 3</hello", "Not supported")
    shell("capsule exec empty /bin/echo PACKED", "\nPACKED\r")
    shell("capsule destroy empty")

    # 外側と内側に同じ名前を作り、参照と停止の範囲を確かめる。
    shell("capsule create work")
    shell("capsule create sibling")
    shell("capsule exec work /bin/sh")
    shell("capsule create child")
    shell("capsule exec child /bin/sh")
    shell("capsule tree", "● child", absent=("● Desktop", "● work", "● sibling"))
    shell("exit")
    shell("capsule tree", "● work", "└── ● child", absent=("● Desktop", "● sibling"))
    shell("exit")
    shell("capsule tree -v", "● Desktop", "● sibling", "● work", "● child", "kernel=")
    shell("capsule exec work /bin/capsule tree", "● work", "└── ● child",
          absent=("● Desktop", "● sibling"))
    shell("capsule exec work /bin/capsule exec child /bin/capsule tree", "● child",
          absent=("● Desktop", "● work", "● sibling"))
    shell("capsule exec work /bin/capsule destroy sibling", "No such file or directory")
    shell("capsule exec work /bin/capsule create --parent=sibling escaped", "No such file or directory")
    shell("capsule inspect sibling", "sibling parent=Sessions")
    shell("capsule list", "sibling parent=Sessions", "work parent=Sessions", absent=("child parent=",))
    shell("capsule exec work /bin/capsule destroy child")
    shell("capsule exec work /bin/capsule create sibling")
    shell("capsule exec work /bin/capsule inspect sibling", "sibling parent=work")
    shell("capsule destroy work")
    shell("capsule tree", "● sibling", absent=("● work",))
    shell("capsule destroy sibling")
    shell("capsule run -c /dev.yaml /bin/isolation sandbox", "SELinux Capsule isolation passed")
    shell("capsule create -c /dev.yaml")
    shell("capsule inspect dev", "parent=Sessions filed=sandbox termd=sandbox ptys=4")
    shell("capsule create --parent=dev --filed=direct --termd=direct sub")
    shell("capsule tree", "● Desktop", "└── ● dev", "    └── ● sub")
    shell("capsule exec sub /bin/sh -c 'echo OK >/scratch/child; cat /scratch/child'", "\nOK\r")
    shell("capsule run --parent=dev /bin/sh -c 'echo x >/scratch/denied'", "Read-only file system")
    for _ in range(3):
        shell("capsule exec dev /bin/echo READY", "\nREADY\r")
    shell("capsule exec dev /bin/true", "No space left on device")
    # 発行上限を使い切った環境とは独立に、同じ構成の別環境を起動できる。
    shell("capsule create -c /dev.yaml blue")
    shell("capsule inspect blue", "parent=Sessions filed=sandbox termd=sandbox ptys=4")
    shell("capsule stop dev")
    shell("capsule destroy dev")
    shell("capsule inspect sub", "No such file or directory")
    shell("capsule exec blue /bin/echo BLUE", "\nBLUE\r")
    shell("capsule destroy blue")
    shell("capsule run -c /dev.yaml /bin/sh -c 'cat /hello; echo x >/scratch/denied'",
          "Hello from PachaOS!", "Read-only file system")
    shell("capsule run --customd=/sbin/producer.elf /bin/echo CUSTOM", "\nCUSTOM\r")
    shell("capsule run -c /services.yaml /bin/echo LINKED", "\nLINKED\r")
    # Desktopにも管理FDや新規デバイスを名前だけで要求する権限はない。
    for source in ("factory", "job", "sessiond", "device", "policy", "missing"):
        spec = "services: {bad: {image: /sbin/producer.elf, inputs: {6: " + source + "}}}"
        shell(f"echo '{spec}' >/scratch/bad.yaml")
        shell("capsule create -c /scratch/bad.yaml denied", "Operation not permitted")
    shell("capsule inspect denied", "No such file or directory")
    shell("capsule run -c /dev.yaml /bin/capsule run --filed=direct /bin/sh -c 'echo x >/scratch/deny'",
          "Read-only file system")
    # 両方のsandboxを二段通してもPTYと読み取り専用の接続が成立する。
    shell("echo 'services: {filed: {mode: sandbox, policy: {read_only: true}}, "
          "termd: {mode: sandbox, policy: {max_ptys: 1}}}' >/scratch/inner.yaml")
    shell("capsule run -c /dev.yaml /bin/capsule run -c /scratch/inner.yaml /bin/cat /hello",
          "Hello from PachaOS!")
    # 子側でread_onlyを省いて再bindしても、委譲元の制約は残る。
    shell("echo 'services: {filed: {mode: sandbox, policy: {root: {bind: /}}}}' >/scratch/rebind.yaml")
    shell("capsule run -c /dev.yaml /bin/capsule run -c /scratch/rebind.yaml /bin/sh -c 'echo x >/scratch/rebind'",
          "Read-only file system")
    shell("capsule run --termd=none /bin/capsule create --termd=direct bad", "Operation not permitted")
    shell("capsule run --termd=none /bin/capsule run --termd=none /bin/echo HEADLESS", "\nHEADLESS\r")
    shell("capsule run --filed=none /bin/cat /hello", "can't open '/hello'")
    shell("capsule run --termd=none /bin/echo NOPTY", "\nNOPTY\r")
    shell("capsule run /bin/false; echo code=$?", "code=1")


def dual_sessions(expect, send, log):
    expect(b"sessiond: termd ready in session 1")
    expect(b"sessiond: termd ready in session 2")
    expect(b"Two shells ready")
    if log.count(b"[termd] Run /sbin/init as init process") != 2:
        raise RuntimeError("Expected two independent console cores")
    expect(b"~ $ ")
    send(b"jobprobe A\n")
    expect(b"foreground-A=2")
    send(b"\x1db")
    expect(b"B> ")
    send(b"jobprobe B\n")
    expect(b"foreground-B=2")
    send(b"\x1da")
    expect(b"A> ")
    send(b"\x1a")
    expect(b"Stopped")
    expect(b"~ $ ")
    send(b"bg\n")
    expect(b"background-A ready")
    send(b"jobs\n")
    expect(b"Running")
    send(b"fg\n")
    expect(b"foreground-A restored")
    send(b"\x03")
    expect(b"~ $ ")
    send(b"echo status=$?\n")
    expect(b"status=130")
    send(b"\x1db")
    expect(b"B> ")
    send(b"ok\n")
    expect(b"foreground-B survived")
    expect(b"~ $ ")
    send(b"\x1da")
    expect(b"A> ")
    send(b"isolation dual\n")
    expect(b"SELinux Capsule isolation passed")
    expect(b"~ $ ")
    send(b"stty rows 37 cols 100\n")
    expect(b"~ $ ")
    send(b"isolation hold\n")
    expect(b"First PTY label active")
    send(b"\x1db")
    expect(b"B> ")
    send(b"isolation dual\n")
    expect(b"SELinux Capsule isolation passed")
    expect(b"~ $ ")
    send(b"stty size\n")
    expect(b"24 80\r")
    send(b"\x1da")
    expect(b"A> ")
    send(b"release\n")
    expect(b"First PTY label restored")
    expect(b"~ $ ")
    send(b"stty size\n")
    expect(b"37 100\r")
    send(b"semantics\n")
    expect(b"Linux process and descriptor semantics passed")
    send(b"runtime\n")
    expect(b"Linux threads memory credentials passed")
    expect(b"~ $ ")
    send(b"/bin/compat\n")
    expect(b"Linux compatibility operations passed")
    expect(b"~ $ ")
    send(b"/bin/pseudofs\n")
    expect(b"Linux virtual files passed uid=1000 online=0-1")
    expect(b"~ $ ")
    send(b"/bin/unix hold\n")
    expect(b"UNIX name reserved")
    send(b"\x1db")
    expect(b"B> ")
    send(b"/bin/unix hold\n")
    expect(b"UNIX name reserved")
    send(b"\n")
    expect(b"~ $ ")
    send(b"\x1da")
    expect(b"A> ")
    send(b"\n")
    expect(b"~ $ ")
    send(b"ps\n")
    expect(b"PID")
    expect(b"/bin/sh")
    expect(b"~ $ ")
    send(b"cat /hello | grep Pacha | wc -l\n")
    expect(b"\n1\r")
    expect(b"~ $ ")
    send(b"exit\n")
    expect(b"Shell A closed")
    send(b"echo remaining-$$\n")
    expect(b"remaining-1\r")


def interactive(expect, send, log):
    if os.getenv("PACHA_DUAL_TEST") == "1":
        dual_sessions(expect, send, log)
    else:
        desktop(expect, send, log)
    send(b"\x1dq")


# UART にはシェルの出力とカーネルの終了通知が混ざる。終了通知が
# マーカーを分断した場合だけ、元の出力をつないで照合する。
THREAD_EXIT = re.compile(rb"\[\d+\.\d+\] Thread \d+ exited result=-?\d+\r?\n")


def check(proc, scenario=interactive):
    log = bytearray()
    raw = bytearray()
    cursor = 0

    def expect(marker):
        nonlocal cursor
        end = time.monotonic() + 90
        while marker not in log[cursor:]:
            remaining = end - time.monotonic()
            if remaining <= 0 or not select.select([proc.stdout], [], [], remaining)[0]:
                raise RuntimeError(f"Timed out waiting for {marker!r}")
            data = os.read(proc.stdout.fileno(), 4096)
            if not data:
                raise RuntimeError(f"Console closed before {marker!r}")
            raw.extend(data)
            log.extend(data)
            log[cursor:] = THREAD_EXIT.sub(b"", log[cursor:])
        cursor = log.index(marker, cursor) + len(marker)

    def send(data):
        proc.stdin.write(data)
        proc.stdin.flush()

    try:
        scenario(expect, send, log)
        expect(b"root: stopped, all service FDs released")
        expect(b"User tasks finished, free pages=")
        expect(b"\n")
        start = re.search(rb"Memory: (\d+) free pages", log)
        module = re.search(rb"Module: \d+ bytes, reclaimed (\d+) pages", log)
        end = re.search(rb"User tasks finished, free pages=(\d+)", log)
        if not (start and module and end and int(start[1]) + int(module[1]) == int(end[1])):
            raise RuntimeError("Console shutdown leaked pages")
        if proc.wait(timeout=10) or any(failure in log for failure in
                (b"capsule: I/O error", b"job control turned off", b"unsupported syscall", b"User fault", b"lpr: exception", b"manager failed",
                 b"BUG: Dentry", b"WARNING: CPU:", b"[storage] Call Trace:", b"filed: service failed")):
            raise RuntimeError("Unexpected console failure")
    except Exception:
        sys.stderr.buffer.write(raw[-4096:])
        raise


if __name__ == "__main__":
    command = [sys.executable, "-Bu", Path(__file__).with_name("console.py"), "--reuse"]
    if os.getenv("PACHA_DUAL_TEST") != "1":
        command.append("--test-nosuid")
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
        try:
            check(proc)
        finally:
            if proc.poll() is None:
                proc.send_signal(2)
    print("Linux console and session teardown passed")
