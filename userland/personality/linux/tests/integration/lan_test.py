"""別々の Supervisor 配下で起動した Linux ELF の間で TCP と UDP を往復させる。"""
from itertools import permutations
from typing import NamedTuple

import login_test


class Node(NamedTuple):
    name: str
    address: str
    identity: str


def three_node_lan(run):
    web = Node("web", "10.42.0.1", "W")
    db = Node("db", "10.42.0.2", "D")
    worker = Node("worker", "10.42.0.3", "Q")
    nodes = (web, db, worker)

    def start(node):
        run(f"capsule create --lan=development {node.name}")
        run(f"capsule inspect {node.name}",
            f"eth0 lan=development {node.address}/24 connected".encode())
        run(f"capsule exec --detach {node.name} /bin/lan-check serve "
            f"{node.address} {node.identity}")

    def probe(source, target):
        run(f"capsule exec {source.name} /bin/lan-check probe "
            f"{target.address} {target.identity}", b"LAN UDP and TCP passed")

    run("capsule network create development 10.42.0.0/24")
    for node in nodes:
        start(node)

    # 全台が同時に同じポートで待ち受け、接続を開始する側も入れ替える。
    for source, target in permutations(nodes, 2):
        probe(source, target)

    # 一台だけを交換し、残った二台の接続性と再割り当て先の応答を調べる。
    run("capsule destroy db")
    probe(web, worker)
    probe(worker, web)
    replacement = Node("replica", db.address, "R")
    start(replacement)
    for peer in (web, worker):
        probe(peer, replacement)
        probe(replacement, peer)

    run("capsule network destroy development")
    for node in (web, worker, replacement):
        run(f"capsule inspect {node.name}", b"disconnected")
        run(f"capsule destroy {node.name}")
    print("Three-node LAN passed: TCP and UDP in all six directions, replacement and teardown")


def virtual_lan(expect, send, log):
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

    def refused(command):
        login_test.shell(expect, send, command.encode())
        run("echo result=$?", b"result=2")

    def probe(client, server):
        run(f"capsule exec {client} /bin/lan-check probe 10.42.0.1 {server}",
            b"LAN UDP and TCP passed")

    three_node_lan(run)
    run("capsule network create dev")
    run("capsule network create other 10.42.0.0/24")
    run("capsule network list", b"dev 10.42.0.0/24", b"other 10.42.0.0/24")
    refused("capsule network create dev")
    refused("capsule create --lan=missing bad")
    refused("capsule create --netd=direct --lan=dev bad")
    refused("capsule create --lan=dev --address=10.42.1.2/24 bad")
    refused("capsule create --lan=dev --gateway=10.0.2.2 bad")

    # リンクを上げた後の経路設定で失敗しても、最初のアドレスは再利用できる。
    invalid_route = "eth0: {connect: dev, routes: {172.16.0.0/16: 10.0.2.2}}"
    run(f"echo 'network: {{interfaces: {{{invalid_route}}}}}' >route.yaml")
    refused("capsule create -c /home/guest/route.yaml route-error")

    run("capsule network create backend 172.16.2.0/24")
    web = "eth0: {connect: dev}, eth1: {connect: backend}"
    run(f"echo 'network: {{interfaces: {{{web}}}}}' >web.yaml")
    run("capsule create -c /home/guest/web.yaml web")
    run("capsule inspect web", b"eth0 lan=dev 10.42.0.1/24 connected")
    run("capsule exec --detach web /bin/lan-check serve 10.42.0.1 A")
    refused("capsule create --lan=dev --address=10.42.0.1/24 duplicate")
    # 子は既存の接続を使える。親の LAN 名から新しいポートは取得できない。
    refused("capsule exec web /bin/capsule create --lan=dev nested")
    run("capsule exec web /bin/capsule run --netd=direct /bin/lan-check probe 10.42.0.1 A",
        b"LAN UDP and TCP passed")

    config = ("{connect: dev, address: 10.42.0.10/24, gateway: 10.42.0.1, "
              "routes: {172.16.0.0/16: 10.42.0.1}}")
    run(f"echo 'network: {{interfaces: {{client0: {config}}}}}' >client.yaml")
    run("capsule create -c /home/guest/client.yaml client")
    run("capsule exec client /bin/busybox ip route",
        b"default via 10.42.0.1 dev client0", b"10.42.0.0/24 dev client0",
        b"172.16.0.0/16 via 10.42.0.1 dev client0")
    probe("client", "A")
    # eth1 のアドレス宛に eth0 側から到達させる。宛先は Web 自身なので転送は不要。
    run("capsule exec --detach web /bin/lan-check serve 172.16.2.1 R")
    run("capsule exec client /bin/lan-check probe 172.16.2.1 R", b"LAN UDP and TCP passed")
    run("capsule create --lan=dev third")
    run("capsule inspect third", b"10.42.0.2/24 connected")
    probe("third", "A")
    run("capsule destroy third")

    # 同じ IP 帯の別 LAN からは応答がない。そこに同じ IP のサーバーを立てて、
    # それぞれ正しい相手に到達することも確認する。
    run("capsule create --lan=other --address=10.42.0.10/24 outside")
    run("capsule exec outside /bin/lan-check isolated 10.42.0.1 A", b"LAN isolation passed")
    run("capsule create --lan=other mirror")
    run("capsule exec --detach mirror /bin/lan-check serve 10.42.0.1 B")
    probe("client", "A")
    probe("outside", "B")
    run("capsule network destroy dev")
    run("capsule inspect client", b"disconnected")
    run("capsule exec client /bin/net-check isolated", b"network socket checks passed")
    probe("outside", "B")
    run("capsule destroy web")
    run("capsule network destroy backend")
    run("capsule destroy client")

    # 2 本目で競合させ、準備済みの 1 本目のアドレスが再利用できるかを調べる。
    run("capsule network create dev 192.168.5.0/24")
    bad = "a: {connect: dev}, b: {connect: other, address: 10.42.0.1/24}"
    run(f"echo 'network: {{interfaces: {{{bad}}}}}' >both.yaml")
    refused("capsule create -c /home/guest/both.yaml both")
    good = "a: {connect: dev, address: 192.168.5.1/24}, b: {connect: other}"
    run(f"echo 'network: {{interfaces: {{{good}}}}}' >both.yaml")
    run("capsule create -c /home/guest/both.yaml dual")
    run("capsule exec dual /bin/busybox ip route", b"192.168.5.0/24 dev a", b"10.42.0.0/24 dev b")
    probe("dual", "B")
    run("capsule network destroy dev")
    probe("dual", "B")
    for name in ("dual", "outside", "mirror"):
        run(f"capsule destroy {name}")
    run("capsule network destroy other")

    # /30 には二つのホストだけを置ける。予約を解放した後は新規に参加できる。
    run("capsule network create small 192.168.6.0/30")
    run("capsule create --lan=small one")
    run("capsule create --lan=small two")
    refused("capsule create --lan=small full")
    run("capsule destroy one")
    run("capsule create --lan=small reused")
    run("capsule inspect reused", b"192.168.6.1/30 connected")
    run("capsule destroy two")
    run("capsule destroy reused")
    run("capsule network destroy small")
    login_test.leave_desktop(expect, send)


if __name__ == "__main__":
    login_test.run(virtual_lan, "--network")
