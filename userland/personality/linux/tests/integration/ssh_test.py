"""ゲスト内の SSH サーバーに複数の OpenSSH クライアントを接続する。"""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import re
import select
import socket
import subprocess
import sys
import tempfile
import time

import ssh_fixture
from terminal_test import check


class Server:
    def __init__(self, directory, port):
        self.directory = directory
        self.port = port

    def client(self, user, tty, key=None):
        # ホストの ssh-agent、config、known_hosts は使わない。多重化もさせない。
        return [
            "ssh", "-F", "/dev/null", "-o", "BatchMode=yes", "-o", "IdentityAgent=none",
            "-o", "IdentitiesOnly=yes", "-o", "StrictHostKeyChecking=yes",
            "-o", f"UserKnownHostsFile={self.directory}/known_hosts",
            "-o", "GlobalKnownHostsFile=/dev/null", "-o", "ConnectTimeout=15",
            "-p", str(self.port), "-i", self.directory / (key or user),
            "-tt" if tty else "-T", f"{user}@127.0.0.1",
        ]

    def run(self, user, command, *, status=0, key=None, data=b""):
        result = subprocess.run([*self.client(user, False, key), command], input=data,
                                capture_output=True, timeout=30)
        if result.returncode != status:
            raise RuntimeError(f"SSH {user}: {command!r} exited {result.returncode}: "
                               f"{result.stdout!r} {result.stderr!r}")
        if status == 255:
            require(result.stderr, b"Permission denied (publickey)")
        return result.stdout

    @contextmanager
    def shell(self, user):
        with subprocess.Popen(self.client(user, True), stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
            try:
                session = Shell(proc)
                session.expect(rb'~ \$ ')
                yield session
                session.send(b"exit 0\n")
                if proc.wait(timeout=10) != 0:
                    raise RuntimeError(f"SSH logout failed for {user}")
            finally:
                if proc.poll() is None:
                    proc.kill()


class Shell:
    def __init__(self, proc):
        self.proc = proc
        self.buffer = b""

    def expect(self, pattern):
        deadline = time.monotonic() + 30
        while not (match := re.search(pattern, self.buffer)):
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.proc.stdout], [], [], left)[0]:
                raise RuntimeError(f"SSH timeout waiting for {pattern!r}: {self.buffer!r}")
            chunk = os.read(self.proc.stdout.fileno(), 4096)
            if not chunk:
                raise RuntimeError(f"SSH shell closed before {pattern!r}: {self.buffer!r}")
            self.buffer += chunk
        output = self.buffer[:match.start()]
        self.buffer = self.buffer[match.end():]
        return output, match

    def send(self, data):
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def run(self, command, status=0):
        # 端末のエコーに出ない区切り文字で終了コードを読む。
        self.send(command.encode() + b"; printf '\\036%s\\037' $?\n")
        output, result = self.expect(rb"\x1e(\d+)\x1f")
        if int(result[1]) != status:
            raise RuntimeError(f"{command!r} exited {result[1]!r}: {output!r}")
        return output.replace(b"\r", b"")


def require(output, marker):
    if marker not in output:
        raise RuntimeError(f"SSH output missing {marker!r}: {output!r}")


def check_commands(server):
    # 別アカウント用の鍵では接続できない。
    server.run("tester", "exit 0", status=255, key="guest")
    for user, uid in ssh_fixture.ACCOUNTS.items():
        result = server.run(user, "/usr/bin/id")
        require(result, f"uid={uid}({user}) gid={uid}({user})".encode())
        require(result, b"context=system_u:system_r:workload_t")
    server.run("guest", "exit 37", status=37)
    print("SSH key authentication and non-PTY commands passed", flush=True)


def check_capsules(server):
    # SSH 接続が切れても作成済みの環境は同じ利用者から管理できる。
    server.run("guest", "capsule create project")
    require(server.run("guest", "capsule list"), b"project")
    if b"project" in server.run("tester", "capsule tree"):
        raise RuntimeError("Another user could list the Capsule")
    server.run("tester", "capsule destroy project", status=2)
    server.run("tester", "capsule create project")
    for user, uid in ssh_fixture.ACCOUNTS.items():
        output = server.run(user, "capsule exec project /usr/bin/id")
        require(output, f"uid={uid}({user})".encode())
        server.run(user, "capsule destroy project")
    command = "capsule run /bin/sh -c 'echo out; echo err >&2'"
    result = subprocess.run([*server.client("tester", False), command], input=b"",
                            capture_output=True, timeout=30, check=True)
    if result.stdout != b"out\n" or result.stderr != b"err\n":
        raise RuntimeError(f"SSH Capsule streams were mixed: {result!r}")
    payload = b"SSH to capsule\n" * 90
    if server.run("guest", "capsule run /bin/cat", data=payload) != payload:
        raise RuntimeError("SSH Capsule did not preserve piped data")
    print("SSH per-user Capsule ownership and non-PTY I/O passed", flush=True)


def terminal(shell, rows, columns):
    output = shell.run("tty")
    match = re.search(rb"/dev/pts/(\d+)\n", output)
    if not match:
        raise RuntimeError(f"Missing PTY name: {output!r}")
    shell.run(f"stty rows {rows} cols {columns}")
    return match[1]


def simultaneous_capsules(guest, tester):
    # 一方の Capsule が入力待ちの間に、別の端末で独立した Capsule を実行する。
    guest.send(b"capsule run /bin/sh -c 'echo ready; read word; echo got-$word; id -u'\n")
    guest.expect(rb"\nready\r*\n")
    require(tester.run("capsule run /usr/bin/id"), b"uid=1002(tester)")
    guest.send(b"input\n")
    guest.expect(rb"\ngot-input\r*\n1000\r*\n")
    guest.expect(rb'~ \$ ')


def same_account(server):
    # 別々のログインで同じ管理対象を使い、入出力は各端末に閉じる。
    with server.shell("guest") as first, server.shell("guest") as second:
        first.run("capsule create shared")
        require(second.run("capsule list"), b"shared")
        require(second.run("capsule exec shared /usr/bin/id"), b"uid=1000(guest)")
        second.run("capsule destroy shared")
        if b"shared" in first.run("capsule tree"):
            raise RuntimeError("Destroyed Capsule is still visible")
    print("SSH simultaneous logins for the same account passed", flush=True)


def check_terminals(server):
    with server.shell("guest") as guest:
        with server.shell("tester") as tester:
            first = terminal(guest, 31, 83)
            second = terminal(tester, 39, 107)
            if first == second:
                raise RuntimeError("Both connections use the same PTY")
            require(guest.run("stty size"), b"31 83\n")
            require(tester.run("stty size"), b"39 107\n")

            # 他人の slave へ書き込めない。無害な空文字列で open だけを試す。
            tester.run(f"test -w /dev/pts/{first.decode()}", status=1)
            denied = tester.run(f"printf '' >/dev/pts/{first.decode()}", status=1)
            require(denied, b"Permission denied")

            simultaneous_capsules(guest, tester)

            # 前景のコマンドへの割り込みは、その端末だけに届く。
            guest.send(b"sh -c 'echo waiting; exec sleep 60'\n")
            guest.expect(rb"\nwaiting\r*\n")
            guest.send(b"\x03")
            guest.expect(rb'~ \$ ')
            require(guest.run("echo $?"), b"130\n")
            require(tester.run("id -u"), b"1002\n")

        require(guest.run("id -u"), b"1000\n")
    print("SSH simultaneous PTYs and Capsules, foreground signals and logout passed", flush=True)


def exercise(server, expect, send, log):
    expect(b"Not backgrounding")
    for service in (b"network", b"storage"):
        require(log, b"SELinux: " + service + b" policy loaded, enforcing=1")
    check_commands(server)
    check_capsules(server)
    check_terminals(server)
    same_account(server)
    send(b"\x1dq")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reuse", action="store_true", help="Reuse the guest SSH server image")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        console = [sys.executable, "-Bu", Path(__file__).with_name("console.py"),
                   "--login", "--network", "--test-ssh", work]
        if not args.reuse:
            subprocess.run([*console, "--build-only"], check=True)

        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            port = listener.getsockname()[1]
        ssh_fixture.keys(work, port)
        server = Server(work, port)
        command = [*console, "--reuse", "--forward", f"tcp:{port}:2222"]
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            try:
                check(proc, lambda *io: exercise(server, *io))
            finally:
                if proc.poll() is None:
                    proc.send_signal(2)
    print("Guest SSH server shutdown passed")


if __name__ == "__main__":
    main()
