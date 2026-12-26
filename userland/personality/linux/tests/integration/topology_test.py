"""一括構築した LAN の寿命、他の管理端との分離、部分失敗時の回収。"""
from pathlib import Path
import tempfile

import login_test
from vpn_fixture import desktop


def setup(guest):
    (guest / "lab.yaml").write_text("""uplinks:
  private: {type: tun, address: 10.88.0.2/24}
networks:
  dev: {subnet: 10.65.0.0/24}
  work: {subnet: 10.66.0.0/24, uplink: private}
capsules:
  provider:
    network: {provide: private}
  web:
    network:
      interfaces:
        first: {connect: dev, address: 10.65.0.10/24}
        second: {connect: work}
  db:
    network:
      interfaces:
        db0: {connect: dev}
  bridge:
    network:
      interfaces:
        other: {connect: existing}
""")
    (guest / "nested.yaml").write_text("""capsules:
  child: {parent: outer}
  outer: {resources: {memory: 96MiB}}
""")
    (guest / "fail.yaml").write_text("""uplinks:
  transient: {type: tun, address: 10.87.0.2/24}
networks:
  scratch: {subnet: 10.67.0.0/24}
capsules:
  first:
    network: {interfaces: {eth0: {connect: scratch}}}
  conflict:
    network: {interfaces: {eth0: {connect: missing}}}
""")


def topology(expect, send, log):
    run = desktop(expect, send, log)

    def refused(command):
        login_test.shell(expect, send, command.encode())
        run("echo status=$?", b"status=2")

    run("capsule network create existing")
    refused("capsule network up retry -c /home/guest/fail.yaml")
    tree = run("capsule network tree", b"existing")
    if b"scratch" in tree or b"transient" in tree:
        raise RuntimeError("Incomplete rollback")
    refused("capsule inspect first")
    run("capsule network up retry -c /home/guest/lab.yaml")
    run("capsule network tree", b"private tun offline", b"provider  provider",
        b"web  first  10.65.0.10", b"web  second  10.66.0.2", b"db  db0", b"group=retry")
    refused("capsule network up retry -c /home/guest/fail.yaml")
    run("capsule network tree", b"web  first", b"bridge  other")
    child = run("capsule exec db /bin/capsule network tree")
    if b"private tun" in child or b"existing" in child or b"group=retry" in child:
        raise RuntimeError("Parent network visible in child")
    refused("capsule exec db /bin/capsule network down retry")
    run("capsule exec --detach web /bin/lan-check serve 10.65.0.10 W")
    run("capsule exec db /bin/lan-check probe 10.65.0.10 W", b"LAN UDP and TCP passed")
    run("capsule network destroy dev")
    run("capsule network create dev 10.65.0.0/24")
    tree = run("capsule network tree", b"web  second", b"db  disconnected  group=retry")
    if b"web  first" in tree or b"db  db0" in tree:
        raise RuntimeError("Stale link shown on replacement LAN")
    run("capsule network down retry")
    tree = run("capsule network tree", b"existing", b"dev  10.65.0.0/24")
    if b"group=retry" in tree or b"private tun" in tree or b"bridge  other" in tree:
        raise RuntimeError("Network teardown failed")
    refused("capsule network down retry")
    run("capsule network destroy dev")
    run("capsule network destroy existing")
    run("capsule network up nested -c /home/guest/nested.yaml")
    run("capsule network tree", b"child  loopback  group=nested", b"outer  loopback")
    run("capsule network down nested")
    refused("capsule inspect child")
    login_test.leave_desktop(expect, send)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        (work / "guest").mkdir()
        setup(work / "guest")
        login_test.run(topology, "--network", "--test-vpn", work)
