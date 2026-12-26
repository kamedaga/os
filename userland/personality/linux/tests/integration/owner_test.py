"""同じ sessiond に異なる実効 UID から接続して名前と寿命の独立性を調べる。"""
import login_test
from vpn_fixture import desktop


def ownership(expect, send, log):
    run = desktop(expect, send, log)

    def absent(command, *names):
        output = run(command)
        for name in names:
            if name.encode() in output:
                raise RuntimeError(f"{command} exposed {name}")

    def refused(command):
        login_test.shell(expect, send, command.encode())
        login_test.status(expect, send, 2)

    def switch(command="su - tester"):
        login_test.prompt(expect, send, command.encode(), b"Password: ", b"switch")
        expect(b"~ $ ")
        run("/usr/bin/id", login_test.TESTER_ID)

    # 作成する名前はすべて同じ。独立した構成かどうかは LAN のアドレスで識別する。
    def setup(user, subnet):
        run("echo 'uplinks: {tunnel: {type: tun, address: 10.88.0.2/24}}' >lab.yaml")
        run(f"echo 'networks: {{lan: {{subnet: {subnet}.0/24, uplink: tunnel}}}}' >>lab.yaml")
        run("echo 'capsules: {box: {network: {interfaces: {eth0: {connect: lan}}}}}' >>lab.yaml")
        run(f"capsule network up lab -c /home/{user}/lab.yaml")
        run("capsule network tree", b"group=lab", b"tunnel tun", f"{subnet}.2".encode())

    setup("guest", "10.65.0")
    switch()

    # 接続先も SELinux ドメインも同じままで、他人の管理対象は選択できない。
    absent("capsule tree", "box")
    absent("capsule list", "box")
    absent("capsule network list", "10.65.0.")
    absent("capsule network tree", "group=lab", "tunnel", "box")
    absent("capsule uplink list", "tunnel")
    run("capsule uplink list", b"physical physical configured")
    for request in (
        "inspect box", "stop box", "destroy box", "exec box /bin/true",
        "create --parent=box child", "create --lan=lan child", "create --provide=tunnel child",
        "network create other --uplink=tunnel", "network destroy lan", "network down lab",
        "uplink destroy tunnel", "uplink destroy physical",
    ):
        refused("capsule " + request)

    setup("tester", "10.66.0")
    absent("capsule network tree", "10.65.0.")
    run("capsule exec box /usr/bin/id", login_test.TESTER_ID)
    run("exit")

    # su の終了後にも tester の構成を残す。guest の同名構成には影響しない。
    run("capsule network tree", b"box  eth0  10.65.0.2")
    absent("capsule network tree", "10.66.0.")
    switch()
    run("capsule network tree", b"box  eth0  10.66.0.2")
    run("capsule network down lab")
    refused("capsule inspect box")
    run("exit")

    run("capsule network tree", b"box  eth0  10.65.0.2", b"tunnel tun")
    run("capsule exec box /usr/bin/id", login_test.GUEST_ID)
    run("capsule network down lab")

    # 子の sessiond への再帰照会でも、親で決めた実効 UID を維持する。
    run("echo 'resources: {memory: 96MiB, kernel: 32MiB}' >outer.yaml")
    run("capsule create -c /home/guest/outer.yaml outer")
    run("capsule exec outer /bin/capsule create guestonly")
    switch("capsule exec outer /bin/sh -c 'exec su - tester'")
    absent("capsule tree", "guestonly")
    run("capsule create testeronly")
    run("capsule tree", b"testeronly")
    run("exit")
    tree = run("capsule tree", b"guestonly")
    if b"testeronly" in tree:
        raise RuntimeError("Recursive listing exposed another owner's Capsule")
    run("capsule destroy outer")
    login_test.leave_desktop(expect, send)


if __name__ == "__main__":
    login_test.run(ownership, "--network")
