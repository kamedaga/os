"""インターネットに経路を持たない試験用の Tor ネットワーク。"""
from pathlib import Path
import os
import socket
import socketserver
import struct
import threading
import subprocess

TOOLS = Path(__file__).resolve().parents[5] / ".artifacts/tor-test/usr"
ENV = dict(os.environ, LD_LIBRARY_PATH=str(TOOLS / "lib/x86_64-linux-gnu"))
TOR = TOOLS / "bin/tor"
AUTHORITY = "10.90.0.1"
TARGET = "198.51.100.42"


class Resolver(socketserver.BaseRequestHandler):
    """リレー用の閉じた DNS。試験用の名前にだけ IPv4 アドレスを返す。"""

    def handle(self):
        data, channel = self.request
        name = b"\x05probe\x04test\x00"
        end = 12 + len(name)
        if data[12:end].lower() != name or len(data) < end + 4:
            return
        answer = b""
        if data[end:end + 4] == struct.pack("!HH", 1, 1):
            answer = struct.pack("!HHHIH", 0xc00c, 1, 1, 60, 4) + socket.inet_aton(TARGET)
            self.server.marker.touch()
        header = data[:2] + struct.pack("!HHHHH", 0x8180, 1, int(bool(answer)), 0, 0)
        channel.sendto(header + data[12:end + 4] + answer, self.client_address)


def authority(work):
    folder = work / "authority"
    keys = folder / "keys"
    keys.mkdir(parents=True, mode=0o700)
    folder.chmod(0o700)
    subprocess.run([TOOLS / "bin/tor-gencert", "--create-identity-key", "--passphrase-fd", "0",
                    "-m", "1"], cwd=keys, check=True, env=ENV, input=b"local-test\n",
                   stdout=subprocess.DEVNULL)
    cert = (keys / "authority_certificate").read_text()
    identity = next(line.split()[1] for line in cert.splitlines() if line.startswith("fingerprint "))
    subprocess.run([TOR, "--list-fingerprint", "--DataDirectory", folder, "--ORPort", "7000",
                    "--Nickname", "authority"], check=True, env=ENV, stdout=subprocess.DEVNULL)
    fingerprint = (folder / "fingerprint").read_text().split()[1]
    return f"DirAuthority authority orport=7000 v3ident={identity} {AUTHORITY}:7100 {fingerprint}"


def start(work):
    # テスト用の宛先はこのネットワーク名前空間内でのみ存在する。
    for ip in (AUTHORITY, TARGET):
        subprocess.run(["ip", "addr", "add", ip + "/32", "dev", "lo"], check=True)
    directory = authority(work)
    dns = socketserver.UDPServer(("127.0.0.1", 53), Resolver)
    dns.marker = work / "resolved"
    threading.Thread(target=dns.serve_forever, daemon=True).start()
    (work / "resolv.conf").write_text("nameserver 127.0.0.1\n")
    common = f"""TestingTorNetwork 1
{directory}
NumCPUs 1
EnforceDistinctSubnets 0
"""
    for index in range(6):
        name = f"relay{index}" if index else "authority"
        folder = work / name
        folder.mkdir(exist_ok=True, mode=0o700)
        settings = common + f"""DataDirectory {folder}
Nickname {name}
Address {AUTHORITY}
ORPort {7000 + index}
DirPort {7100 + index}
SocksPort 0
AssumeReachable 1
ExitPolicyRejectPrivate 0
ExitPolicyRejectLocalInterfaces 0
ServerDNSResolvConfFile {work}/resolv.conf
ServerDNSDetectHijacking 0
ExitPolicy accept *:8080, reject *:*
IPv6Exit 0
ContactInfo local-test
Log notice stdout
"""
        if not index:
            settings += """AuthoritativeDirectory 1
V3AuthoritativeDirectory 1
AuthDirMaxServersPerAddr 12
TestingV3AuthInitialVotingInterval 15
TestingV3AuthInitialVoteDelay 3
TestingV3AuthInitialDistDelay 3
V3AuthVotingInterval 15
V3AuthVoteDelay 3
V3AuthDistDelay 3
TestingDirAuthVoteExit *
TestingDirAuthVoteGuard *
"""
        rc = folder / "torrc"
        rc.write_text(settings)
        with (folder / "log").open("w") as log:
            subprocess.Popen([TOR, "-f", rc], env=ENV, stdout=log, stderr=log)
    return common


def configure(work):
    common = start(work)
    (work / "guest/torrc").write_text(common + f"""DataDirectory /home/guest/tor-data
Log notice file /home/guest/tor.log
SocksPort 10.73.0.1:9050
TransPort 10.73.0.1:9040
DNSPort 10.73.0.1:5353
ClientRejectInternalAddresses 0
ClientDNSRejectInternalAddresses 0
""")
