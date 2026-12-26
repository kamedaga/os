"""Ubuntu の Linux-PAM と glibc を使う、使い捨てのログイン試験用 rootfs。"""
from pathlib import Path
import shutil
import subprocess

LIB = Path("/lib/x86_64-linux-gnu")
PASSWORD_HASH = (
    "$6$pachaTEST$uEqAxcjtE2QGYlnLj9GCp65i9IRgp4OKPxX30yDHJhox7JdH5mig"
    "NFJnC2Dy5/st8RQpPTg2ZxG/FUJDgvCkO1"
)

# su と sudo のどちらのパスワードを照合したか、試験で区別できるようにする。
TARGET_HASH = (
    "$6$pachaTarget$Ou2Q3WOSYg05zCJ08495iYfQMXy6C7Bls.64FzSQPZ/wfFZc6jIQR8"
    "XIc3D0XGanuCdJRAAbcwHqDnka7NG1J."
)


def install_binaries(tree):
    # ホストから取り込むのはバイナリだけ。設定とアカウントはすべて試験用に作る。
    libraries = (
        "libpam.so.0", "libpam_misc.so.0", "libaudit.so.1", "libcap-ng.so.0",
        "libapparmor.so.1", "libcrypto.so.3", "libssl.so.3", "libz.so.1",
        "libc.so.6", "libcrypt.so.1", "libselinux.so.1", "libpcre2-8.so.0",
    )
    for name in ("login", "getent"):
        shutil.copy(Path("/usr/bin") / name, tree / "bin" / name)
    shutil.copy("/lib64/ld-linux-x86-64.so.2", tree / "lib64")
    for name in libraries:
        shutil.copy(LIB / name, tree / "lib/x86_64-linux-gnu")
    for name in ("pam_unix.so", "pam_selinux.so", "pam_exec.so", "pam_deny.so"):
        shutil.copy(LIB / "security" / name, tree / "usr/lib/x86_64-linux-gnu/security")

    # ホストの作業ディレクトリには setuid ビットを付けない。
    for name in ("su", "sudo", "id"):
        shutil.copyfile(Path("/usr/bin") / name, tree / "usr/bin" / name)
        (tree / "usr/bin" / name).chmod(0o755)
    for name in ("libsudo_util.so.0", "sudoers.so", "sesh"):
        shutil.copy(Path("/usr/libexec/sudo") / name, tree / "usr/libexec/sudo")

    source = Path(__file__).with_name("login_check.c")
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-fPIE", "-pie",
                    source, "-o", tree / "bin/login-check"], check=True)


def passwd(shell="/bin/sh"):
    return (
        "root:x:0:0:root:/root:/bin/sh\n"
        f"guest:x:1000:1000:Guest:/home/guest:{shell}\n"
        "tester:x:1002:1002:Tester:/home/tester:/bin/sh\n"
        "expired:x:1001:1001:Expired:/:/bin/sh\n"
    )


def shadow(root="!"):
    return (
        f"root:{root}:1:0:99999:7:::\n"
        f"guest:{PASSWORD_HASH}:1:0:99999:7:::\n"
        f"tester:{TARGET_HASH}:1:0:99999:7:::\n"
        f"expired:{PASSWORD_HASH}:1:0:99999:7::1:\n"
    )


def accounts(etc):
    (etc / "nsswitch.conf").write_text("passwd: files\ngroup: files\nshadow: files\n")
    (etc / "passwd").write_text(passwd())
    (etc / "group").write_text(
        "root:x:0:\n"
        "tty:x:5:\n"
        "guest:x:1000:\n"
        "tester:x:1002:\n"
        "expired:x:1001:\n"
        "audio:x:29:guest\n"
        "video:x:44:guest\n"
    )
    (etc / "shadow").write_text(shadow())
    (etc / "shadow").chmod(0o600)


def pam_config(probe=False):
    # 両方向とも login_t で補助プログラムを実行できる位置に置く。
    rules = [
        "auth required pam_unix.so",
        "account required pam_unix.so",
        "session required pam_selinux.so close",
        "session required pam_unix.so",
    ]
    if probe:
        rules.append("session required pam_exec.so stdout /bin/login-check session")
    rules.append("session required pam_selinux.so open")
    return "\n".join(rules) + "\n"


def install_switching(tree):
    etc = tree / "etc"
    (etc / "hosts").write_text("127.0.0.1 localhost pachaos\n")
    (etc / "shells").write_text("/bin/sh\n")
    pam = (
        "auth required pam_unix.so\n"
        "account required pam_unix.so\n"
        "session required pam_unix.so\n"
    )
    for service in ("su", "su-l", "sudo"):
        (etc / "pam.d" / service).write_text(pam)

    (etc / "sudoers").write_text(
        # この環境が持つ slave は一つ。コマンドごとに同じ端末で再認証する。
        "Defaults !use_pty,timestamp_timeout=0\n"
        "Defaults lecture=never,passwd_tries=1\n"
        'guest ALL=(root) /bin/id "", /usr/bin/id "", '
        "/bin/cat /root/probe, /bin/capsule tree\n"
    )
    (tree / "root/probe").write_text("privileged read passed\n")


def install(tree):
    directories = (
        "etc/pam.d", "home/guest", "home/tester", "root", "tmp", "run",
        "var/log", "var/run", "var/lib/sudo", "lib64", "lib/x86_64-linux-gnu",
        "usr/bin", "usr/libexec/sudo", "usr/lib/x86_64-linux-gnu/security",
    )
    for name in directories:
        (tree / name).mkdir(exist_ok=True, parents=True)
    install_binaries(tree)
    etc = tree / "etc"
    install_switching(tree)
    accounts(etc)
    (etc / "login.defs").write_text(
        "ENV_PATH PATH=/bin:/usr/bin:/sbin:/usr/sbin\n"
        "ENV_SUPATH PATH=/bin:/usr/bin:/sbin:/usr/sbin\n"
        "TTYGROUP tty\nTTYPERM 0600\n"
        "LOGIN_RETRIES 4\nLOGIN_TIMEOUT 120\n"
    )
    (etc / "pam.d/login").write_text(pam_config())
    policy = etc / "selinux/kobox"
    (policy / "contexts").mkdir(parents=True, exist_ok=True)
    (etc / "selinux/config").write_text("SELINUX=enforcing\nSELINUXTYPE=kobox\n")
    (policy / "seusers").write_text("guest:system_u\ntester:system_u\n")
    (policy / "contexts/default_contexts").write_text("system_r:login_t system_r:workload_t\n")
    for name in ("var/run/utmp", "var/log/wtmp", "var/log/btmp", "var/log/lastlog"):
        (tree / name).touch()


def ownership(tree):
    # mkfs.ext4 -d が取り込んだホストの UID/GID を残さない。
    for path in [tree, *sorted(tree.rglob("*"))]:
        name = "/" if path == tree else "/" + str(path.relative_to(tree))
        owner = {"/home/guest": 1000, "/home/tester": 1002}.get(name, 0)
        yield f"set_inode_field {name} uid {owner}"
        yield f"set_inode_field {name} gid {owner}"
        if path.is_symlink():
            continue
        if path.is_dir():
            yield f"set_inode_field {name} mode 040755"
        elif path.name != "shadow":
            mode = "0100755" if path.stat().st_mode & 0o111 else "0100644"
            yield f"set_inode_field {name} mode {mode}"
    for name in ("su", "sudo"):
        yield f"set_inode_field /usr/bin/{name} mode 0104755"
        yield f"ea_set /usr/bin/{name} security.selinux system_u:object_r:auth_exec_t"
    yield "set_inode_field /etc/sudoers mode 0100440"
    yield "set_inode_field /home/tester mode 040700"
    yield "set_inode_field /root mode 040700"
    yield "set_inode_field /root/probe mode 0100600"
    yield "ea_set /bin/sh security.selinux system_u:object_r:shell_exec_t"
    yield "ea_set /etc/shadow security.selinux system_u:object_r:shadow_t"
    yield "set_inode_field /home/guest mode 040700"
    yield "set_inode_field /tmp mode 041777"


def instrument(directory, scenario):
    # root への su を試す一時コピーだけロックを解除する。
    if scenario == "su-root":
        source = directory / "shadow"
        source.write_text(shadow(
            "$6$pachaTemporary$HMgFm6V9.qgTpG/CTn3i3LUz6FGroxzWCkUShauAapxEjSckHYYbg"
            "fwxiYcuOQO2x4/QrXZl3K..6LKFc2.t8/"
        ))
        yield "rm /etc/shadow"
        yield f"write {source} /etc/shadow"
        yield "set_inode_field /etc/shadow uid 0"
        yield "set_inode_field /etc/shadow gid 0"
        yield "set_inode_field /etc/shadow mode 0100600"
        yield "ea_set /etc/shadow security.selinux system_u:object_r:shadow_t"
        return

    # 試験用コピーでだけ PAM の開始・終了を観測する。
    updates = {"/etc/pam.d/login": pam_config(probe=True)}
    if scenario == "deny":
        updates["/etc/pam.d/login"] += "account required pam_deny.so\n"
    if scenario == "broken-shell":
        updates["/etc/passwd"] = passwd("/bin/missing-shell")
    for target, content in updates.items():
        source = directory / Path(target).name
        source.write_text(content)
        yield f"rm {target}"
        yield f"write {source} {target}"
        yield f"set_inode_field {target} uid 0"
        yield f"set_inode_field {target} gid 0"
        yield f"set_inode_field {target} mode 0100644"
