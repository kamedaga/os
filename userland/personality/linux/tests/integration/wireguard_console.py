"""既存のログインイメージから、WireGuard を試すための一時環境を作る。"""
import base64
import configparser
from contextlib import contextmanager
from ipaddress import IPv4Address, IPv4Interface
from pathlib import Path
import shutil
import tempfile


# 初回だけ出口を作り、利用側のシェルを起動する前に鍵ファイルを削除する。
# 二回目からは同じ LAN に参加する。失効後の別回線への切り替えは行わない。
VPN = """#!/bin/sh
set -e
if [ -f /home/guest/.vpn.key ]; then
    capsule uplink create vpn -c /home/guest/.vpn.yaml
    if ! capsule network create vpn --uplink=vpn; then
        capsule uplink destroy vpn
        exit 1
    fi
    busybox rm /home/guest/.vpn.key /home/guest/.vpn.yaml
fi
exec capsule run --lan=vpn /bin/sh -c 'export PS1="(vpn) $ "; exec /bin/sh -i'
"""

VPN_IP = """#!/bin/sh
set -e
trace=$(curl -4 -fsS --max-time 15 https://www.cloudflare.com/cdn-cgi/trace)
printf '%s\\n' "$trace" | busybox grep -E '^(ip|loc)='
"""


def key(text):
    data = base64.b64decode(text, validate=True)
    if len(data) != 32 or not any(data):
        raise ValueError
    return base64.b64encode(data).decode("ascii")


def read_profile(path):
    # wg-quick のフックや経路設定を実行せず、対応する値だけを検証して渡す。
    parser = configparser.ConfigParser(interpolation=None, inline_comment_prefixes=("#", ";"))
    try:
        parser.read_string(path.read_text(encoding="utf-8-sig"))
        if parser.defaults() or set(parser.sections()) != {"Interface", "Peer"}:
            raise ValueError
        interface = parser["Interface"]
        peer = parser["Peer"]
        if set(interface) - {"address", "dns", "privatekey"}:
            raise ValueError
        if set(peer) - {"publickey", "endpoint", "allowedips", "persistentkeepalive"}:
            raise ValueError
        if {item.strip() for item in peer["AllowedIPs"].split(",")} not in (
                {"0.0.0.0/0"}, {"0.0.0.0/0", "::/0"}):
            raise ValueError

        address = IPv4Interface(interface["Address"])
        dns = IPv4Address(interface["DNS"])
        host, port_text = peer["Endpoint"].rsplit(":", 1)
        endpoint = IPv4Address(host)
        port = int(port_text)
        keepalive = int(peer.get("PersistentKeepalive", "0"))
        if not 1 <= port <= 65535 or not 0 <= keepalive <= 65535:
            raise ValueError
        private = key(interface["PrivateKey"])
        public = key(peer["PublicKey"])
    except OSError as error:
        raise SystemExit(f"Cannot read WireGuard profile: {error.strerror}") from None
    except (configparser.Error, KeyError, ValueError):
        # ConfigParser の例外には秘密鍵を含む行が入ることがある。
        raise SystemExit("Expected a single-peer IPv4 WireGuard profile with DNS, "
                         "AllowedIPs 0.0.0.0/0, an IPv4 endpoint and no extra options") from None

    config = f"""type: wireguard
address: {address}
dns: {dns}
endpoint: {endpoint}:{port}
peer_public_key: {public}
private_key_file: /home/guest/.vpn.key
keepalive: {keepalive}
"""
    return private, config


def install(work, profile, image, disk):
    private, config = read_profile(profile)
    commands = []
    files = (
        ("/home/guest/.vpn.key", private, 1000, "0100600"),
        ("/home/guest/.vpn.yaml", config, 1000, "0100600"),
        ("/bin/vpn", VPN, 0, "0100755"),
        ("/bin/vpn-ip", VPN_IP, 0, "0100755"),
    )
    with tempfile.TemporaryDirectory(dir=work) as staging:
        for target, contents, uid, mode in files:
            source = Path(staging) / Path(target).name
            source.write_text(contents)
            commands.extend([f"write {source} {target}",
                             f"set_inode_field {target} uid {uid}",
                             f"set_inode_field {target} mode {mode}"])
        disk.edit_ext4(image, commands, scratch=work)


@contextmanager
def workspace(profile, original, disk):
    # パーティションの編集用コピー、シリアルログ、QEMU の差分も同じ場所に置く。
    with tempfile.TemporaryDirectory(dir="/dev/shm", prefix="pacha-vpn-") as directory:
        work = Path(directory)
        image = work / "guest.img"
        shutil.copyfile(original, image)
        install(work, profile, image, disk)
        print("IPv4 only. Log in as guest, then use vpn-ip, vpn, vpn-ip and exit.", flush=True)
        yield work, disk.arguments(image)
