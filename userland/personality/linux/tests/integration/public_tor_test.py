"""公開 Tor と利用者の WireGuard 出口を同一ゲストで比較する。"""
import argparse
from dataclasses import dataclass
from ipaddress import IPv4Address
import json
import os
from pathlib import Path
import re
import tempfile
import time

import login_test
from vpn_fixture import desktop
from wireguard_console import read_profile

CLIENTS = ("normal", "vpn", "tor", "tor-vpn")


@dataclass(frozen=True)
class Gateway:
    config: str
    address: str
    client: str


ROUTERS = {
    "direct": Gateway("torrc", "10.45.0.1", "tor"),
    "vpn": Gateway("torrc-vpn", "10.46.0.1", "tor-vpn"),
}

# 4 台とも準備を終えてから HTTPS 接続を始める。
PROBE = r"""#!/bin/sh
cd /home/guest || exit 1
echo ready > "$1.ready"
while [ ! -f start ]; do sleep 1; done
curl -4fsS --max-time 35 --output "$1.json" --write-out '%{remote_ip}' \
    https://check.torproject.org/api/ip > "$1.server" 2>"$1.err"
echo $? > "$1.done"
"""


def prepare(guest, profile):
    private, config = read_profile(profile)
    (guest / ".vpn.key").write_text(private)
    (guest / ".vpn.yaml").write_text(config)
    (guest / "lab.yaml").write_bytes(Path(__file__).with_name("public-tor.yaml").read_bytes())
    (guest / "probe.sh").write_text(PROBE)
    for name, router in ROUTERS.items():
        (guest / router.config).write_text(f"""ClientOnly 1
DataDirectory /home/guest/data-{name}
Log notice file /home/guest/{name}.log
SocksPort 0
TransPort {router.address}:9040
DNSPort {router.address}:5353
NumCPUs 1
ClientUseIPv6 0
AvoidDiskWrites 1
""")


def bootstrap(run):
    for name, router in ROUTERS.items():
        run(f"capsule exec --detach gateway-{name} /bin/tor -f /home/guest/{router.config}")
    pending = dict.fromkeys(ROUTERS, 0)
    deadline = time.monotonic() + 240
    while pending and time.monotonic() < deadline:
        run("sleep 3")
        for name in list(pending):
            status = run(f"busybox tail -12 {name}.log")
            matches = re.findall(rb"Bootstrapped (\d+)%", status)
            if matches and int(matches[-1]) > pending[name]:
                pending[name] = int(matches[-1])
                print(f"Tor via {name}: {pending[name]}%")
            if pending[name] == 100:
                del pending[name]
    if pending:
        raise RuntimeError(f"Tor bootstrap timed out: {pending}")


def wait_for(run, suffix, seconds):
    paths = " ".join(f"{name}.{suffix}" for name in CLIENTS)
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = run(f"busybox wc -l {paths}")
        if re.search(fr"\b{len(CLIENTS)}\s+total".encode(), result):
            return
        run("sleep 1")
    raise RuntimeError(f"Timed out waiting for {suffix}")


def compare(run):
    for name in CLIENTS:
        run(f"capsule exec --detach {name} /bin/sh /home/guest/probe.sh {name}")
    wait_for(run, "ready", 15)
    run("echo go > start")
    wait_for(run, "done", 45)
    exits = {}
    for name in CLIENTS:
        status = run(f"cat {name}.done {name}.err")
        if not re.search(rb"\n0\r", status):
            raise RuntimeError(f"curl failed in {name}")
        result = run(f"cat {name}.json")
        body = re.search(rb"\{[^{}]+\}", result)
        if not body:
            raise RuntimeError(f"No response from {name}")
        data = json.loads(body[0])
        exits[name] = IPv4Address(data["IP"])
        print(f"{name}: {exits[name]} Tor={data['IsTor']}")
        if data["IsTor"] is not (name in ("tor", "tor-vpn")):
            raise RuntimeError(f"Wrong Tor status for {name}")
    print(f"Distinct IPv4 addresses: {len(set(exits.values()))}")
    if exits["normal"] == exits["vpn"]:
        raise RuntimeError("VPN and direct addresses match")


def check_disconnect(run):
    # DNS に依存しないように、直前に接続したサーバーを IP で指定する。
    result = run("cat normal.server")
    server = IPv4Address(re.search(rb"\n([0-9.]+)", result)[1].decode())
    target = f"--resolve check.torproject.org:443:{server} https://check.torproject.org/api/ip"

    def blocked(name):
        response = run(f"capsule exec {name} /bin/curl -4sS --max-time 6 {target}")
        if not re.search(rb"curl: \((7|28|35|52|56)\)", response) or b"IsTor" in response:
            raise RuntimeError(f"Unexpected response after disconnect: {name}")
        print(f"{name}: blocked after disconnect")

    run("capsule destroy gateway-direct")
    blocked("tor")
    run("capsule uplink destroy tunnel")
    blocked("vpn")
    blocked("tor-vpn")
    run(f"capsule exec normal /bin/curl -4fsS --max-time 15 {target}", b"IsTor")
    print("Direct route still reachable")


def exercise(expect, send, log):
    run = desktop(expect, send, log)
    run("capsule uplink create tunnel -c /home/guest/.vpn.yaml")
    run("busybox rm .vpn.key .vpn.yaml")
    run("capsule network up lab -c /home/guest/lab.yaml")
    tree = run("capsule network tree", b"group=lab", b"gateway-vpn  wan0")
    print(tree.decode(errors="replace").split("~ $")[0])
    for router in ROUTERS.values():
        name = router.client
        resolver = f"nameserver {router.address}".encode()
        run(f"capsule exec {name} /bin/cat /etc/resolv.conf", resolver)
        routes = run(f"capsule exec {name} /bin/busybox ip -6 route")
        if b"local ::1" not in routes or b"default" in routes:
            raise RuntimeError(f"Unexpected IPv6 routes in {name}")
    bootstrap(run)
    compare(run)
    for name in ("tor", "tor-vpn"):
        run(f"capsule exec {name} /bin/busybox nslookup -type=A www.torproject.org",
            b"Name:", b"Address:")
    check_disconnect(run)
    run("capsule network down lab")
    login_test.leave_desktop(expect, send)


def check_dns(work):
    # 通常側の DNS を対照にする。Tor のみで解決した名前は外側に現れない。
    trace = (work / "nic.pcap").read_bytes().lower()
    if b"\x05check\x0atorproject\x03org\x00" not in trace:
        raise RuntimeError("No control DNS query on the test NIC")
    if b"\x03www\x0atorproject\x03org\x00" in trace:
        raise RuntimeError("Plaintext Tor DNS query on the test NIC")
    print("No plaintext Tor test DNS name on the test NIC")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", type=Path)
    args = parser.parse_args()
    # QEMU の差分、ext4 の編集用コピーも含めて一時ファイルをメモリ上に置く。
    with tempfile.TemporaryDirectory(dir="/dev/shm", prefix="pacha-public-") as directory:
        work = Path(directory)
        os.environ["TMPDIR"] = directory
        guest = work / "guest"
        guest.mkdir()
        prepare(guest, args.profile)
        login_test.run(exercise, "--network", "--test-vpn", work, "--trace-test-nic")
        check_dns(work)
