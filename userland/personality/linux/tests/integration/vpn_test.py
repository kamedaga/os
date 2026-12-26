"""二つの独立した出口で同じ LAN アドレスと宛先を使用する。"""
from contextlib import ExitStack
from pathlib import Path
import tempfile

import login_test
from network_test import http
from vpn_fixture import blocked, desktop, peer


def exercise(expect, send, log, port, peers):
    run = desktop(expect, send, log)

    def refused(line):
        login_test.shell(expect, send, line.encode())
        run("echo refused=$?", b"refused=2")

    url = f"http://10.0.2.2:{port}/"

    def probe(name):
        run(f"capsule exec {name} /bin/curl -fsS --max-time 7 {url}", f"VPN_PEER_{name}".encode())

    run(f"curl -fsS {url}", b"PACHA_NETWORK_OK")
    run("capsule uplink list", b"physical physical configured")
    refused("capsule network create bad --uplink=unknown")
    run("busybox chmod 0644 /home/guest/east.key")
    refused("capsule uplink create east -c /home/guest/east.yaml")
    run("busybox chmod 0600 /home/guest/east.key")
    for name in ("east", "west"):
        run(f"capsule uplink create {name} -c /home/guest/{name}.yaml")
        run(f"capsule network create {name} --uplink={name} --allow=10.0.2.2")
        run(f"capsule create --lan={name} {name}")
        run(f"capsule exec {name} /bin/cat /etc/resolv.conf", b"nameserver 10.88.0.1")
        probe(name)

    run("capsule uplink list", b"east wireguard configured", b"west wireguard configured")
    # WireGuard の LAN 側上限を越える MTU は、予約の時点で拒否する。
    run("echo 'network: {interfaces: {eth0: {connect: east, mtu: 1500}}}' > too-large.yaml")
    refused("capsule create -c /home/guest/too-large.yaml large")
    run("capsule exec east /bin/busybox ip link show eth0", b"mtu 1420")
    refused("capsule exec east /bin/capsule network create other --uplink=west")
    refused("capsule exec east /bin/capsule uplink destroy west")
    refused("capsule create --provide=east unexpected")
    refused("capsule network create conflict --uplink=east")
    run("capsule network create second 10.77.0.0/24 --uplink=east --allow=10.0.2.2")
    run("capsule create --lan=second extra")
    run(f"capsule exec extra /bin/curl -fsS --max-time 7 {url}", b"VPN_PEER_east")
    run("capsule destroy extra")
    run("capsule network destroy second")
    peers["east"].terminate()
    peers["east"].wait(timeout=5)
    blocked(run, "east", url)
    probe("west")
    run("capsule uplink destroy west")
    if b"nameserver" in run("capsule exec west /bin/cat /etc/resolv.conf"):
        raise RuntimeError("Revoked uplink still supplies a resolver")
    blocked(run, "west", url)
    run("capsule uplink create west -c /home/guest/west.yaml")
    run("capsule network list", b"uplink=west revoked")
    blocked(run, "west", url)
    run("capsule uplink destroy west")
    run(f"curl -fsS {url}", b"PACHA_NETWORK_OK")
    for name in ("east", "west"):
        run(f"capsule destroy {name}")
        run(f"capsule network destroy {name}")
    run("capsule uplink destroy east")
    login_test.leave_desktop(expect, send)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory, http() as port, ExitStack() as stack:
        work = Path(directory)
        (work / "guest").mkdir()
        peers = {name: stack.enter_context(peer(work, name, port)) for name in ("east", "west")}

        def vpn(expect, send, log):
            exercise(expect, send, log, port, peers)

        login_test.run(vpn, "--network", "--test-vpn", work)
