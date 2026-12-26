"""ゲストからホストの一時 HTTP・SSH サーバーへ接続し、名前空間と認可を検査する。"""
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import os
import pwd
import re
import socket
import subprocess
import tempfile
import threading
import time

import login_test


class Response(BaseHTTPRequestHandler):
    def do_GET(self):
        body = b"PACHA_NETWORK_OK\n"
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


@contextmanager
def http():
    with HTTPServer(("127.0.0.1", 0), Response) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server.server_port
        finally:
            server.shutdown()
            thread.join()


@contextmanager
def ssh(directory):
    # 接続先はループバックだけにし、一時鍵で固定コマンドだけを実行する。
    for name in ("host", "client"):
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "",
                        "-f", directory / name], check=True)
    username = pwd.getpwuid(os.getuid()).pw_name
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    public = (directory / "client.pub").read_text()
    command = 'restrict,command="echo PACHA_SSH_OK" '
    (directory / "authorized_keys").write_text(command + public)
    host = (directory / "host.pub").read_text()
    (directory / "known_hosts").write_text(f"[10.0.2.2]:{port} {host}")
    config = directory / "config"
    config.write_text(f"""Port {port}
ListenAddress 127.0.0.1
PidFile {directory}/pid
HostKey {directory}/host
AuthorizedKeysFile {directory}/authorized_keys
PasswordAuthentication no
KbdInteractiveAuthentication no
AuthenticationMethods publickey
AllowUsers {username}
DisableForwarding yes
PermitTTY no
UsePAM no
""")
    with subprocess.Popen(["/usr/sbin/sshd", "-D", "-e", "-f", config]) as server:
        try:
            deadline = time.monotonic() + 5
            while not (directory / "pid").is_file():
                if server.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("Test sshd failed to start")
                time.sleep(0.02)
            yield (f"ssh -F /dev/null -o BatchMode=yes -o StrictHostKeyChecking=yes "
                   f"-o UserKnownHostsFile=/etc/ssh_known_hosts -p {port} "
                   f"-i /home/guest/key {username}@10.0.2.2 true")
        finally:
            server.terminate()


def exercise(expect, send, log, url, connect):
    expect(b"SELinux: network policy loaded, enforcing=1")
    expect(b"netd: DHCP address=10.0.2.15 DNS=10.0.2.3")
    login_test.enter_desktop(expect, send)

    def run(command, *results):
        start = len(log)
        login_test.shell(expect, send, command.encode())
        output = bytes(log[start:])
        for result in results:
            if result not in output:
                raise RuntimeError(f"{command} missing {result!r}")
        return output

    def namespace(prefix, mode):
        output = run(f"{prefix}/bin/net-check {mode}", b"network socket checks passed")
        return int(re.search(rb"network namespace (\d+)", output)[1])

    desktop = namespace("", "direct")
    run("net-denied denied", b"network SELinux denial passed")
    run("cat /etc/resolv.conf", b"nameserver 10.0.2.3")
    answer = run("busybox nslookup example.com", b"Address:", b"Name:")
    addresses = re.findall(rb"Address:\s*([0-9A-Fa-f:.]+)", answer.split(b"Name:", 1)[1])
    if not any(b":" in ip for ip in addresses) or not any(b"." in ip for ip in addresses):
        raise RuntimeError("Expected both A and AAAA answers")
    run(f"curl -fsS {url}", b"PACHA_NETWORK_OK")
    run(f"wget -q -O - {url}", b"PACHA_NETWORK_OK")
    run(connect, b"PACHA_SSH_OK")
    run("capsule run --netd=none /bin/net-check none", b"network disabled passed")
    run("capsule run --netd=none /bin/capsule create --netd=direct escape")
    run("echo refused=$?", b"refused=2")
    run(f"capsule run --netd=direct /bin/curl -fsS {url}", b"PACHA_NETWORK_OK")
    run("capsule create --netd=sandbox red")
    run("echo 'services: {netd: sandbox}' >blue.yaml")
    run("capsule create -c /home/guest/blue.yaml blue")
    run("capsule inspect blue", b"netd=sandbox")
    resolver = run("capsule exec blue /bin/cat /etc/resolv.conf")
    if b"nameserver" in resolver:
        raise RuntimeError("A sandbox inherited the uplink resolver")
    red = namespace("capsule exec red ", "isolated")
    blue = namespace("capsule exec blue ", "isolated")
    if len({desktop, red, blue}) != 3:
        raise RuntimeError("Sibling network namespaces overlap")
    nested = "capsule exec red /bin/capsule run --netd="
    if namespace(nested + "direct ", "isolated") != red:
        raise RuntimeError("Nested direct did not inherit the restricted network")
    if namespace(nested + "sandbox ", "isolated") in {desktop, red, blue}:
        raise RuntimeError("Nested sandbox did not get a private network")
    run("capsule destroy red")
    if namespace("capsule exec blue ", "isolated") != blue:
        raise RuntimeError("Peer teardown changed the surviving namespace")
    run("capsule destroy blue")
    login_test.leave_desktop(expect, send)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(dir=Path.home(), prefix=".pacha-net-") as workspace:
        keys = Path(workspace)
        subprocess.run(["cc", "-fPIE", "-pie", "-o", keys / "net-check",
                        Path(__file__).with_name("network_check.c")], check=True)
        with http() as port, ssh(keys) as command:
            def network(expect, send, log):
                exercise(expect, send, log, f"http://10.0.2.2:{port}/", command)
            login_test.run(network, "--network", "--test-network", keys)
