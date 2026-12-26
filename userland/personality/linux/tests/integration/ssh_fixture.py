"""ゲスト用 SSH サーバーと、試験のたびに破棄する鍵の準備。"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

import network_fixture

ACCOUNTS = {"guest": 1000, "tester": 1002}
CACHE = Path(__file__).resolve().parents[5] / ".artifacts/ssh-server/root"


def tools():
    # 既存バイナリをそのまま使う。未導入ならホストのパッケージを変更せず展開する。
    server = shutil.which("dropbear")
    keygen = shutil.which("dropbearkey")
    if server and keygen:
        return Path(server), Path(keygen), os.environ

    server = CACHE / "usr/sbin/dropbear"
    keygen = CACHE / "usr/bin/dropbearkey"
    libs = CACHE / "usr/lib/x86_64-linux-gnu"
    required = (server, keygen, libs / "libtommath.so.1", libs / "libtomcrypt.so.1")
    if not all(path.exists() for path in required):
        CACHE.mkdir(exist_ok=True, parents=True)
        with tempfile.TemporaryDirectory() as work:
            subprocess.run(["apt-get", "download", "dropbear-bin", "libtomcrypt1", "libtommath1"],
                           cwd=work, check=True)
            for package in Path(work).glob("*.deb"):
                subprocess.run(["dpkg-deb", "-x", package, CACHE], check=True)
    env = dict(os.environ, LD_LIBRARY_PATH=str(libs))
    return server, keygen, env


def install(tree):
    server, _, env = tools()
    network_fixture.install_program(tree, server, env)


def keys(directory, port):
    _, keygen, env = tools()
    result = subprocess.check_output([keygen, "-t", "ed25519", "-f", directory / "hostkey"],
                                     text=True, env=env)
    public = next(line for line in result.splitlines() if line.startswith("ssh-ed25519 "))
    (directory / "known_hosts").write_text(f"[127.0.0.1]:{port} {public}\n")
    for user in ACCOUNTS:
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", directory / user],
                       check=True)


def instrument(directory):
    yield f"write {directory}/hostkey /root/hostkey"
    yield "set_inode_field /root/hostkey uid 0"
    yield "set_inode_field /root/hostkey gid 0"
    yield "set_inode_field /root/hostkey mode 0100600"
    for user, uid in ACCOUNTS.items():
        folder = f"/home/{user}/.ssh"
        yield f"mkdir {folder}"
        yield f"set_inode_field {folder} uid {uid}"
        yield f"set_inode_field {folder} gid {uid}"
        yield f"set_inode_field {folder} mode 040700"
        yield f"write {directory}/{user}.pub {folder}/authorized_keys"
        yield f"set_inode_field {folder}/authorized_keys uid {uid}"
        yield f"set_inode_field {folder}/authorized_keys gid {uid}"
        yield f"set_inode_field {folder}/authorized_keys mode 0100600"
