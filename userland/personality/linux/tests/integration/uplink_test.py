"""外向きの NAT と受信ポートの転送、別 LAN の拒否規則を同じ起動で調べる。"""
import argparse
from pathlib import Path
import re
import socket
import subprocess
import tempfile

import login_test
from network_test import http, ssh


def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def forwarded(tcp, udp, identity):
    # QEMU がホスト側の TCP 接続を受理するだけでは成功と判定できない。
    with socket.create_connection(("127.0.0.1", tcp), timeout=4) as sock:
        if sock.recv(1) != identity:
            raise RuntimeError("Wrong TCP forwarding target")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.settimeout(4)
        sock.connect(("127.0.0.1", udp))
        sock.send(b"?")
        if sock.recv(1) != identity:
            raise RuntimeError("Wrong UDP forwarding target")


def exercise(expect, send, log, http_port, other_port, connect, tcp, udp, public):
    expect(b"SELinux: network policy loaded, enforcing=1")
    expect(b"netd: DHCP address=10.0.2.15 DNS=10.0.2.3")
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

    def refused(command):
        login_test.shell(expect, send, command.encode())
        run("echo refused=$?", b"refused=2")

    def blocked(name, target):
        output = run(f"capsule exec {name} /bin/curl --max-time 2 -fsS {target}", b"curl: (28)")
        if b"PACHA_NETWORK_OK" in output:
            raise RuntimeError("Unexpected HTTP access")

    url = f"http://10.0.2.2:{http_port}/"
    ssh_port = re.search(r"-p (\d+)", connect)[1]
    refused("capsule network create bad --dns=none")
    refused("capsule network create bad 10.0.2.0/24 --internet")
    refused("capsule network create bad 8.8.8.0/24 --internet")
    refused("capsule network create bad --internet --publish=tcp:1122:10.42.0.1:22")
    refused("capsule network create bad --internet --publish=udp:1122:10.43.0.2:22")

    # 同一ポート番号の TCP と UDP を別々に公開できる。
    config = (f"{{internet: true, subnet: 10.42.0.0/24, "
              f"allow: [tcp:10.0.2.2:{http_port}, tcp:10.0.2.2:{ssh_port}], "
              "publish: [tcp:15888:10.42.0.2:18763, udp:15888:10.42.0.2:18763]}")
    run(f"echo '{config}' >net.yaml")
    run("capsule network create web -c /home/guest/net.yaml")
    run("capsule network list", b"web 10.42.0.0/24 internet")
    refused("capsule network create clash 10.42.0.128/25 --internet")
    refused("capsule network create clash 10.43.0.0/24 --internet --publish=tcp:15888:10.43.0.2:22")
    refused("capsule create --lan=web --address=10.42.0.1/24 gateway")
    run("capsule create --lan=web client")
    run("capsule inspect client", b"10.42.0.3/24 connected")
    run("capsule exec client /bin/busybox ip route", b"default via 10.42.0.1 dev eth0")
    run("capsule exec client /bin/cat /etc/resolv.conf", b"nameserver 10.0.2.3")
    run("capsule exec client /bin/busybox nslookup example.com", b"Name:", b"Address:")
    run(f"capsule exec client /bin/curl -fsS {url}", b"PACHA_NETWORK_OK")
    run(f"capsule exec client /bin/wget -q -O - {url}", b"PACHA_NETWORK_OK")
    run(f"capsule exec client /bin/{connect}", b"PACHA_SSH_OK")
    # 同じ IP 上で動作中の別ポートには、許可リストを通らず接続できない。
    alternate = f"http://10.0.2.2:{other_port}/"
    run(f"curl -fsS {alternate}", b"PACHA_NETWORK_OK")
    blocked("client", alternate)
    child = "capsule exec client /bin/capsule network"
    refused(f"{child} create escape 10.99.0.0/24 --internet")
    run(f"{child} create local 10.99.0.0/24")
    run(f"{child} destroy local")
    run("capsule create --lan=web --address=10.42.0.2/24 server")
    run("capsule exec --detach server /bin/lan-check serve 10.42.0.2 P")
    run("capsule exec client /bin/lan-check probe 10.42.0.2 P", b"LAN UDP and TCP passed")
    forwarded(tcp, udp, b"P")

    # 拒否は一致する許可より優先。別 LAN の公開先には直接転送しない。
    run("capsule network create locked 10.43.0.0/24 --internet --dns=none "
        f"--allow=10.0.2.2 --allow=10.42.0.0/24 --deny=tcp:10.0.2.2/32:{http_port}")
    run("capsule create --lan=locked other")
    if b"nameserver" in run("capsule exec other /bin/cat /etc/resolv.conf"):
        raise RuntimeError("DNS was not disabled")
    blocked("other", url)
    run("capsule exec other /bin/lan-check isolated 10.42.0.2 P", b"LAN isolation passed")
    run(f"capsule exec client /bin/curl -fsS {url}", b"PACHA_NETWORK_OK")
    run("capsule network destroy web")
    run("capsule inspect client", b"disconnected")
    if b"nameserver" in run("capsule exec client /bin/cat /etc/resolv.conf"):
        raise RuntimeError("DNS survived revocation")
    for name in ("client", "server", "other"):
        run(f"capsule destroy {name}")
    run("capsule network destroy locked")

    # 再利用した公開ポートの応答が新しい LAN のサーバーから届くことを確認する。
    run("capsule network create fresh 10.44.0.0/24 --internet --dns=10.0.2.3 "
        "--publish=tcp:15888:10.44.0.8:18763 --publish=udp:15888:10.44.0.8:18763")
    run("capsule create --lan=fresh --address=10.44.0.8/24 replacement")
    run("capsule exec --detach replacement /bin/lan-check serve 10.44.0.8 R")
    run("capsule exec replacement /bin/cat /etc/resolv.conf", b"nameserver 10.0.2.3")
    blocked("replacement", url)
    if public:
        run("capsule exec replacement /bin/curl -4 --max-time 12 -fsS https://example.com/",
            b"Example Domain")
        run("capsule exec replacement /bin/wget -T 10 -t 1 -q -O - http://example.com/",
            b"Example Domain")
    forwarded(tcp, udp, b"R")
    run("capsule destroy replacement")
    run("capsule network destroy fresh")
    login_test.leave_desktop(expect, send)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--public", action="store_true", help="Also fetch example.com over HTTP and HTTPS")
    args = parser.parse_args()
    tcp_port = free_port(socket.SOCK_STREAM)
    udp_port = free_port(socket.SOCK_DGRAM)
    with tempfile.TemporaryDirectory(dir=Path.home(), prefix=".pacha-uplink-") as workspace:
        keys = Path(workspace)
        subprocess.run(["cc", "-fPIE", "-pie", "-o", keys / "net-check",
                        Path(__file__).with_name("network_check.c")], check=True)
        with http() as port, http() as alternate, ssh(keys) as command:
            def uplink(expect, send, log):
                exercise(expect, send, log, port, alternate, command, tcp_port, udp_port, args.public)

            login_test.run(uplink, "--network", "--test-network", keys,
                           "--forward", f"tcp:{tcp_port}:15888",
                           "--forward", f"udp:{udp_port}:15888")
    print("Capsule NAT, DNS, HTTP, SSH, filtering and TCP/UDP port forwarding passed")
