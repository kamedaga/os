"""ホストの通常回線と切り離した Linux 名前空間に VPN の対向先を置く。"""
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import os
import select
import signal
import socket
import subprocess
import sys

import network_fixture
import login_test

TOOLS = Path(__file__).resolve().parents[5] / ".artifacts/vpn-test/usr"
WG = TOOLS / "bin/wg"
OPENVPN = TOOLS / "sbin/openvpn"
ENV = dict(os.environ, LD_LIBRARY_PATH=str(TOOLS / "lib/x86_64-linux-gnu"))


def desktop(expect, send, log):
    expect(b"SELinux: network policy loaded, enforcing=1")
    login_test.enter_desktop(expect, send)

    def run(command, *markers):
        start = len(log)
        login_test.shell(expect, send, command.encode())
        output = bytes(log[start:])
        for marker in markers:
            if marker not in output:
                raise RuntimeError(f"{command} missing {marker!r}")
        if not markers and b"capsule:" in output:
            raise RuntimeError(f"{command} failed")
        return output

    return run


def blocked(run, name, url):
    result = run(f"capsule exec {name} /bin/curl -fsS --max-time 3 {url}", b"curl: (")
    if b"PACHA_NETWORK_OK" in result or b"VPN_PEER_" in result:
        raise RuntimeError(f"{name} leaked to a different uplink")


def instrument(work, tree):
    commands = []
    for path in sorted((work / "guest").iterdir()):
        target = f"/home/guest/{path.name}"
        commands.extend([f"write {path} {target}",
                         f"set_inode_field {target} uid 1000",
                         f"set_inode_field {target} mode 0100600"])

    # 追加の Linux ELF はテスト用ディスクの一時コピーにだけ入れる。
    if (work / "guest/client.conf").exists():
        program, env = OPENVPN, ENV
    elif (work / "guest/torrc").exists():
        import tor_fixture
        program, env = tor_fixture.TOR, tor_fixture.ENV
    else:
        return commands

    (work / "bin").mkdir()
    (work / "lib/x86_64-linux-gnu").mkdir(parents=True)
    if program == OPENVPN:
        probe = work / "bin/tunnel-check"
        subprocess.run(["cc", "-fPIE", "-pie", "-Wall", "-Wextra", "-Werror",
                        "-o", probe, Path(__file__).with_name("tunnel_check.c")], check=True)
        commands.extend([f"write {probe} /bin/tunnel-denied",
                         "set_inode_field /bin/tunnel-denied mode 0100755",
                         "ea_set /bin/tunnel-denied security.selinux system_u:object_r:auth_exec_t"])
    network_fixture.install_program(work, program, env)
    for folder in ("bin", "lib/x86_64-linux-gnu"):
        for path in (work / folder).iterdir():
            if not (tree / folder / path.name).exists():
                commands.append(f"write {path} /{folder}/{path.name}")
    return commands


def wg_keys(path):
    secret = subprocess.check_output([WG, "genkey"])
    path.write_bytes(secret)
    path.chmod(0o600)
    return subprocess.check_output([WG, "pubkey"], input=secret, text=False).decode().strip()


def wireguard(work, name, port):
    public = wg_keys(work / name)
    guest = work / "guest"
    client = wg_keys(guest / f"{name}.key")
    (work / f"{name}.peer").write_text(client)
    (guest / f"{name}.yaml").write_text(f"""type: wireguard
address: 10.88.0.2/24
dns: 10.88.0.1
endpoint: 10.0.2.2:{port}
private_key_file: /home/guest/{name}.key
peer_public_key: {public}
""")


def certificate(folder, name):
    key = folder / f"{name}.key"
    cert = folder / f"{name}.crt"
    subprocess.run(["openssl", "req", "-new", "-newkey", "ec", "-pkeyopt",
                    "ec_paramgen_curve:prime256v1", "-nodes", "-x509", "-days", "2",
                    "-subj", f"/CN={name}", "-keyout", key, "-out", cert],
                   check=True, stderr=subprocess.PIPE)
    fingerprint = subprocess.check_output(
        ["openssl", "x509", "-in", cert, "-noout", "-fingerprint", "-sha256"], text=True)
    return fingerprint.strip().split("=", 1)[1]


def openvpn(work, kind, port):
    guest = work / "guest"
    server = certificate(work, "server")
    client = certificate(guest, "client")
    gateway = "gateway: 10.88.0.1\n" if kind == "tap" else ""
    (guest / "user.yaml").write_text(f"type: {kind}\naddress: 10.88.0.2/24\n{gateway}")
    common = f"""dev {kind}0
proto udp4
disable-dco
ifconfig-noexec
route-noexec
data-ciphers AES-256-GCM
cipher AES-256-GCM
verb 3
"""
    (work / "server.conf").write_text(common + f"""tls-server
dh none
local 127.0.0.1
lport 51820
cert {work}/server.crt
key {work}/server.key
peer-fingerprint {client}
""")
    # 通常回線への漏れを検出するため、内側の HTTP と外側の UDP は同じ IP を使う。
    # 二つは別の名前空間にあり、外側のパケットが TUN に戻る経路はない。
    (guest / "client.conf").write_text(common + f"""tls-client
nobind
allow-recursive-routing
remote 10.0.2.2 {port}
cert /home/guest/client.crt
key /home/guest/client.key
peer-fingerprint {server}
log /home/guest/vpn.log
""")


def configure_peer(work, name):
    if name in ("tun", "tap"):
        device = name + "0"
        subprocess.run(["ip", "tuntap", "add", "dev", device, "mode", name], check=True)
        subprocess.Popen([OPENVPN, "--config", work / "server.conf"], env=ENV,
                         stdout=sys.stderr)
        return device
    subprocess.run(["ip", "link", "add", "wg0", "type", "wireguard"], check=True)
    public = (work / f"{name}.peer").read_text()
    subprocess.run([WG, "set", "wg0", "listen-port", "51820", "private-key", work / name,
                    "peer", public, "allowed-ips", "10.88.0.2/32"], check=True)
    return "wg0"


class Reply(BaseHTTPRequestHandler):
    def do_GET(self):
        data = f"VPN_PEER_{self.server.identity}\n".encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *args):
        pass


def serve(work, name, outside, port, tor):
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    device = configure_peer(work, name)
    subprocess.run(["ip", "addr", "add", "10.88.0.1/24", "dev", device], check=True)
    subprocess.run(["ip", "link", "set", device, "up"], check=True)
    # どの経路でも同じ宛先を使う。通常回線に流れた場合は別の本文が返る。
    subprocess.run(["ip", "addr", "add", "10.0.2.2/32", "dev", "lo"], check=True)
    address = "10.0.2.2"
    if tor:
        import tor_fixture
        tor_fixture.configure(work)
        address = tor_fixture.TARGET
    with ThreadingHTTPServer((address, port), Reply) as server, socket.socket(type=socket.SOCK_DGRAM) as inside:
        server.identity = name
        inside.connect(("127.0.0.1", 51820))
        source = None
        print("ready", flush=True)
        while True:
            readable, _, _ = select.select([server, outside, inside], [], [])
            if outside in readable:
                data, source = outside.recvfrom(65536)
                inside.send(data)
            if inside in readable and source:
                reply = inside.recv(65536)
                outside.sendto(reply, source)
            if server in readable:
                server.handle_request()


@contextmanager
def peer(work, name, http_port, *, tor=False):
    # 新しい名前空間にはホストの loopback に bind 済みの UDP FD だけを渡す。
    with socket.socket(type=socket.SOCK_DGRAM) as outside:
        outside.bind(("127.0.0.1", 0))
        configure = openvpn if name in ("tun", "tap") else wireguard
        configure(work, name, outside.getsockname()[1])
        args = ["unshare", "-Urn", sys.executable, "-B", __file__, work, name,
                str(outside.fileno()), str(http_port), str(int(tor))]
        with subprocess.Popen(args, pass_fds=(outside.fileno(),), stdout=subprocess.PIPE,
                              start_new_session=True) as proc:
            try:
                if not select.select([proc.stdout], [], [], 10)[0] or proc.stdout.readline() != b"ready\n":
                    raise RuntimeError(f"VPN peer {name} did not start")
                yield proc
            finally:
                # 起動途中で親が終了しても、同じグループ内のリレーを回収する。
                try:
                    os.killpg(proc.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass


if __name__ == "__main__":
    serve(Path(sys.argv[1]), sys.argv[2], socket.socket(fileno=int(sys.argv[3])), int(sys.argv[4]), bool(int(sys.argv[5])))
