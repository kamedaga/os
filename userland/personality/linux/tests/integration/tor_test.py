"""別の Capsule から WireGuard の先にある閉じた Tor 試験網を利用する。"""
from pathlib import Path
import tempfile
import textwrap

import login_test
from tor_fixture import TARGET
from vpn_fixture import desktop, peer


def topology(guest):
    link = (guest / "relay.yaml").read_text()
    lab = Path(__file__).with_name("tor-lab.yaml").read_text()
    uplink = textwrap.indent(link, "    ")
    (guest / "lab.yaml").write_text(f"uplinks:\n  tunnel:\n{uplink}\n{lab}\n")


def exercise(expect, send, log):
    run = desktop(expect, send, log)
    run("capsule network up lab -c /home/guest/lab.yaml")
    run("capsule network tree", b"tunnel wireguard configured", b"group=lab",
        b"router  wan0", b"router  lan0", b"socks  eth0", b"transparent  eth0")
    url = f"http://{TARGET}:8080/"
    socks = "--socks5-hostname 10.73.0.1:9050"

    def denied(name, options=""):
        result = run(f"capsule exec {name} /bin/curl -fsS --max-time 4 {options} {url}", b"curl: (")
        if b"VPN_PEER_" in result:
            raise RuntimeError("Unexpected direct connection")

    denied("socks")
    denied("router")
    denied("transparent")
    run("capsule exec --detach router /bin/tor -f /home/guest/torrc")
    for _ in range(24):
        status = run("sleep 2; busybox tail -5 tor.log")
        if b"Bootstrapped 100%" in status:
            break
    else:
        raise RuntimeError("Tor client failed to build a circuit")

    run(f"capsule exec socks /bin/curl -fsS --max-time 15 {socks} {url}", b"VPN_PEER_relay")
    print("Tor over WireGuard via SOCKS passed")
    run(f"capsule exec transparent /bin/curl -fsS --max-time 15 {url}", b"VPN_PEER_relay")
    print("Transparent TCP passed")
    run("capsule exec transparent /bin/cat /etc/resolv.conf", b"nameserver 10.73.0.1")
    run("capsule exec transparent /bin/curl -4fsS --max-time 15 http://probe.test:8080/",
        b"VPN_PEER_relay")
    print("Transparent DNS passed")
    run("capsule uplink destroy tunnel")
    denied("socks", socks)
    denied("transparent")
    run("capsule network tree", b"revoked=tunnel", b"transparent  eth0")
    run("capsule network down lab")
    tree = run("capsule network tree")
    if b"group=lab" in tree:
        raise RuntimeError("Network not released")
    login_test.leave_desktop(expect, send)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        (work / "guest").mkdir()
        with peer(work, "relay", 8080, tor=True):
            topology(work / "guest")
            login_test.run(exercise, "--network", "--test-vpn", work)
            if not (work / "resolved").is_file():
                raise RuntimeError("The exit did not query the test DNS server")
