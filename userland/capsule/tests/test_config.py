"""不正な設定はLinux側でsessiondへの要求を作る前に拒否する。"""
from pathlib import Path
import subprocess
import tempfile
import unittest


class CapsuleConfig(unittest.TestCase):
    def test_rejected_settings(self):
        cases = [
            ("network: {interfaces: {}}", "expected at least one network interface"),
            ("services: {filed: sandbox}", "missing sandbox policy"),
            ("services: {filed: {mode: sandbox, policy: {read_only: false}}}", "expected read_only: true"),
            ("services: {termd: {mode: sandbox, policy: {max_ptys: 0}}}", "invalid limit"),
            ("services: {termd: {mode: sandbox, policy: {max_ptys: 1, other: yes}}}", "unknown YAML key"),
            ("services: {filed: none, filed: direct}", "duplicate YAML key"),
            ("name: foo\n---\nname: bar", "expected a single document"),
            ("resources: {memory: 30KB}", "invalid unit"),
        ]
        for policy, error in [
            ("connect: test, address: 10.1.1.1/33", "expected a LAN prefix between 8 and 30"),
            ("connect: test, gateway: bad", "invalid IPv4 address"),
            ("connect: test, mtu: 1279", "expected an MTU between 1280 and 1500"),
            ("connect: test, mtu: 1501", "expected an MTU between 1280 and 1500"),
            ("connect: test, routes: {192.168.1.4/24: 10.1.1.1}", "route destination must be a network prefix"),
            ("connect: test, connect: other", "duplicate YAML key"),
            ("connect: test, route: invalid", "unknown YAML key"),
        ]:
            cases.append(("network: {interfaces: {eth0: {" + policy + "}}}", error))
        cases.append(("services: {netd: none}\nnetwork: {interfaces: {eth0: {connect: test}}}",
                      "interfaces require sandbox netd"))
        for policy, error in [
            ("root: {bind: /, tmpfs: true}", "choose one mount type"),
            ("root: {bind: /../etc}", "invalid mount component"),
            ("root: {tmpfs: true}, mounts: {rel: {bind: /}}", "expected an absolute mount path"),
            ("root: {bind: /}, mounts: {/: {bind: /lib}}", "use root for /"),
            ("root: {bind: /, size: 1MiB}", "invalid mount size"),
            ("root: {overlay: /}, mounts: {/tmp: {tmpfs: false}}", "expected tmpfs: true"),
        ]:
            cases.append(("services: {filed: {mode: sandbox, policy: {" + policy + "}}}", error))
        self.reject_config(["create"], cases)

    def test_rejected_gateway_settings(self):
        cases = [
            ("internet: true\nuplink: exit", "choose one uplink"),
            ("internet: yes", "expected internet: true or false"),
            ("internet: true\ndns: 255.255.255.255", "invalid IPv4 address"),
            ("dns: none", "network rules and DNS require --uplink or --internet"),
            ("allow: []", "expected a nonempty list of network rules"),
            ("deny: [10.0.0.1/8]", "expected a network prefix"),
            ("allow: [10.1.1.1:80]", "a port requires tcp or udp"),
            ("allow: [udp:10.1.1.1:65536]", "port out of range"),
            ("publish: ['tcp:8080:10.1.1.1:']", "expected a port number"),
            ("publish: [udp:53:10.1.1.1:53]", "expected external port >= 1024 and a target"),
            ("publish: [icmp:8080:10.1.1.1:80]", "expected tcp or udp for port forwarding"),
            ("internet: true\nallow: [10.1.1.1]\nallow: []", "duplicate YAML key"),
            ("internet: true\nunknown: true", "unknown YAML key"),
        ]
        self.reject_config(["network", "create", "test"], cases)

    def test_rejected_uplinks(self):
        cases = [
            ("type: physical", "expected wireguard, tun or tap"),
            ("type: tun\naddress: 10.88.0.2/24\nendpoint: x", "unknown YAML key"),
            ("type: tap\naddress: 10.88.0.2/24", "TAP requires a gateway"),
            ("type: wireguard\nprivate_key: secret", "unknown YAML key"),
            ("type: wireguard\naddress: 10.88.0.2/24\nkeepalive: 65536",
             "invalid keepalive interval"),
            ("type: wireguard\naddress: 10.88.0.2/24\nendpoint: 192.0.2.1:51820\n"
             "peer_public_key: invalid\nprivate_key_file: /missing", "invalid WireGuard peer key"),
        ]
        self.reject_config(["uplink", "create", "test"], cases)

    def test_rejected_topologies(self):
        self.reject_config(["network", "up", "lab"], [
            ("{}", "empty network configuration"),
            ("networks: {a: {}, a: {}}", "duplicate YAML key"),
            ("capsules: {a: {exec: /bin/sh}}", "network up uses named capsules without exec"),
            ("capsules: {a: {parent: b}, b: {parent: a}}", "cyclic capsule parents"),
            ("capsules: {a: {network: {provide: vpn, interfaces: {}}}}",
             "provider cannot specify another network"),
            ("capsules: {router: {services: {netd: direct}, network: {provide: vpn}}}",
             "provider cannot specify another network"),
            ("networks: {lan: {unknown: true}}", "unknown YAML key"),
            ("networks: {lan: {}}\n---\nnetworks: {}", "expected a single document"),
        ])

    def test_rejected_redirects(self):
        cases = []
        for rule, message in [
            ("tcp: 0", "port out of range"),
            ("udp: 65536", "port out of range"),
            ("tcp: 80, 'tcp:443': 443", "duplicate redirect protocol"),
            ("'udp:bad': 53", "expected a port number"),
            ("icmp: 1", "expected tcp or udp for redirect"),
            ("tcp4: 1", "expected a redirect protocol and optional port"),
        ]:
            config = "network: {interfaces: {eth0: {connect: lan, redirect: {" + rule + "}}}}"
            cases.append((config, message))
        self.reject_config(["create"], cases)

    @classmethod
    def setUpClass(cls):
        workspace = tempfile.TemporaryDirectory()
        cls.addClassCleanup(workspace.cleanup)
        cls.cli = Path(workspace.name) / "capsule"
        build = Path(__file__).resolve().parents[1] / "build.sh"
        subprocess.run(["bash", build, cls.cli], check=True)

    def reject_config(self, command, cases):
        config = self.cli.with_name("test.yaml")
        for source, error in cases:
            with self.subTest(source=source):
                config.write_text(source)
                result = subprocess.run([self.cli, *command, "-c", config], capture_output=True, text=True)
                self.assertEqual(result.returncode, 2)
                self.assertEqual(result.stderr.strip(), f"capsule: {error}")


if __name__ == "__main__":
    unittest.main()
