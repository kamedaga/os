"""未改変の OpenVPN を提供側の Capsule で起動し、別の Capsule から通信する。"""
from pathlib import Path
import sys
import tempfile

import login_test
from network_test import http
from vpn_fixture import blocked, desktop, peer


def exercise(expect, send, log, port, kind):
    run = desktop(expect, send, log)

    run("capsule uplink create private -c /home/guest/user.yaml")
    run("capsule network create work --uplink=private --allow=10.0.2.2")
    run("capsule create --lan=work client")
    run("capsule create --provide=private service")
    run("/bin/tunnel-check deny", b"TUN access denied")
    run("capsule exec client /bin/tunnel-check deny", b"TUN access denied")
    run("capsule exec service /bin/sh -c '/bin/tunnel-denied deny; exit $?'", b"TUN access denied")
    run(f"capsule exec service /bin/tunnel-check {kind}", b"TUN device FD passed")
    run("capsule uplink list", f"private {kind} offline".encode())
    run("capsule exec service /bin/openvpn --version", b"OpenVPN 2.")
    run("capsule exec --detach service /bin/openvpn --config /home/guest/client.conf")
    for _ in range(6):
        status = run("sleep 1; cat /home/guest/vpn.log")
        if b"Initialization Sequence Completed" in status:
            break
        if b"Exiting due to fatal error" in status:
            raise RuntimeError("OpenVPN failed")
    else:
        raise RuntimeError("OpenVPN not ready")
    run("capsule uplink list", f"private {kind} configured".encode())
    if b"nameserver" in run("capsule exec client /bin/cat /etc/resolv.conf"):
        raise RuntimeError("VPN without DNS inherited the physical resolver")
    url = f"http://10.0.2.2:{port}/"
    run(f"capsule exec client /bin/curl -fsS --max-time 8 {url}", f"VPN_PEER_{kind}".encode())
    # 利用者を残したまま、一方ではプロセスを、他方では出口を先に失う。
    if kind == "tun":
        run("capsule destroy service")
        run("capsule uplink list", b"private tun offline")
    else:
        run("capsule uplink destroy private")
        run("capsule network list", b"uplink=private revoked")
        run("capsule destroy service")
    blocked(run, "client", url)
    run("capsule destroy client")
    run("capsule network destroy work")
    if kind == "tun":
        run("capsule uplink destroy private")
    login_test.leave_desktop(expect, send)


def test(kind):
    with tempfile.TemporaryDirectory() as directory, http() as port:
        work = Path(directory)
        (work / "guest").mkdir()
        with peer(work, kind, port):
            def vpn(expect, send, log):
                exercise(expect, send, log, port, kind)

            login_test.run(vpn, "--network", "--test-vpn", work)
    print(f"OpenVPN {kind} passed")


if __name__ == "__main__":
    for device in sys.argv[1:] or ("tun", "tap"):
        test(device)
