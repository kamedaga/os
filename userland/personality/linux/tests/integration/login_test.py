"""PTY から login、su、sudo を操作し、認証とセッションの境界を確認する。"""
from pathlib import Path
import subprocess
import sys

from terminal_test import check

ROOT_ID = b"uid=0(root) gid=0(root) groups=0(root) context=system_u:system_r:workload_t"


GUEST_ID = b"uid=1000(guest) gid=1000(guest) groups=1000(guest),29(audio),44(video)"
TESTER_ID = b"uid=1002(tester) gid=1002(tester) groups=1002(tester) context=system_u:system_r:workload_t"


def authenticate(expect, send, user, password):
    expect(b"pachaos login: ")
    send(user + b"\n")
    expect(b"Password: ")
    send(password + b"\n")


def shell(expect, send, line, *answers):
    send(line + b"\n")
    for answer in answers:
        expect(answer)
    expect(b"~ $ ")


def desktop(expect, send, log):
    # 通常イメージにも、試験用の PAM フックなしで入れること。
    enter_desktop(expect, send)
    shell(expect, send, b"login-check", b"Linux login credentials and terminal passed")
    shell(expect, send, b"ptys", b"Linux multiple PTYs passed")
    shell(expect, send, b"echo pipe-ok | capsule run /bin/cat", b"\npipe-ok\r")
    shell(expect, send, b"getent passwd guest", b"guest:x:1000:1000:Guest:/home/guest:/bin/sh")
    shell(expect, send, b"getent group audio", b"audio:x:29:guest")
    shell(expect, send, b"echo $USER $LOGNAME $HOME $SHELL", b"guest guest /home/guest /bin/sh")
    shell(expect, send, b"pwd", b"\n/home/guest\r")
    shell(expect, send, b"echo saved >note && cat note", b"\nsaved\r")
    shell(expect, send, b"cat /etc/shadow", b"Permission denied")
    shell(expect, send, b"cat /proc/self/status", b"CapPrm:\t0000000000000000",
          b"CapEff:\t0000000000000000", b"CapAmb:\t0000000000000000")
    # 端末を引き継いだ新しい SID の前景グループに Ctrl+C が届くこと。
    send(b"sh -c 'echo ready-for-interrupt; exec sleep 30'\n")
    expect(b"\nready-for-interrupt\r")
    send(b"\x03")
    expect(b"~ $ ")
    shell(expect, send, b"echo status=$?", b"status=130")
    shell(expect, send, b"capsule run /usr/bin/id", GUEST_ID)
    send(b"exit\n")
    expect(b"login workload exited (0)")


def enter_desktop(expect, send):
    authenticate(expect, send, b"guest", b"pacha")
    expect(b"~ $ ")


def leave_desktop(expect, send):
    # 子の終了後も、親の実・実効・保存 ID、補助グループ、端末とラベルを確認する。
    shell(expect, send, b"login-check", b"Linux login credentials and terminal passed")
    send(b"exit\n")
    expect(b"login workload exited (0)")


def prompt(expect, send, line, question, password):
    send(line + b"\n")
    expect(question)
    send(password + b"\n")


def status(expect, send, code):
    shell(expect, send, b"echo status=$?", f"\nstatus={code}\r".encode())


def tester_capsules(expect, send, log):
    # シェルの初期値と異なるログイン先でも、作成先の FileD が同じ利用者を扱う。
    authenticate(expect, send, b"tester", b"switch")
    expect(b"~ $ ")
    shell(expect, send, b"/usr/bin/id", TESTER_ID)
    shell(expect, send, b"capsule run /usr/bin/id", TESTER_ID)
    shell(expect, send, b"capsule create box")
    shell(expect, send, b"capsule exec box /usr/bin/id", TESTER_ID)
    shell(expect, send, b"capsule exec box /bin/capsule run /usr/bin/id", TESTER_ID)
    shell(expect, send, b"capsule exec box /bin/sh -c 'echo private >/home/tester/note'")
    status(expect, send, 0)
    shell(expect, send, b"cat note", b"\nprivate\r")
    shell(expect, send, b"capsule exec box /bin/sh -c 'echo denied >/home/guest/note'")
    status(expect, send, 1)
    shell(expect, send, b"capsule destroy box")
    send(b"exit\n")
    expect(b"login workload exited (0)")


def switch_user(expect, send, log):
    enter_desktop(expect, send)

    # 呼び出し元のパスワードでは tester になれない。root はロック済み。
    for command in (b"su - tester -c id", b"su -c id"):
        prompt(expect, send, command, b"Password: ", b"pacha")
        expect(b"su: Authentication failure")
        expect(b"~ $ ")
        status(expect, send, 1)

    shell(expect, send, b"capsule create original")
    status(expect, send, 0)
    prompt(expect, send, b"su - tester", b"Password: ", b"switch")
    expect(b"~ $ ")
    shell(expect, send, b"/usr/bin/id", TESTER_ID)
    shell(expect, send, b"echo $USER $LOGNAME $HOME", b"tester tester /home/tester")
    shell(expect, send, b"pwd", b"\n/home/tester\r")
    shell(expect, send, b"cat /root/probe", b"Permission denied")

    # 切替先で同じ名前を使える。切替元の資源を参照・撤去することはできない。
    shell(expect, send, b"capsule destroy original")
    status(expect, send, 2)
    shell(expect, send, b"capsule create original")
    status(expect, send, 0)
    shell(expect, send, b"capsule exec original /usr/bin/id", TESTER_ID)
    shell(expect, send, b"capsule destroy original")
    status(expect, send, 0)
    shell(expect, send, b"exit 23")
    status(expect, send, 23)
    shell(expect, send, b"capsule exec original /usr/bin/id", GUEST_ID)
    shell(expect, send, b"capsule destroy original")
    leave_desktop(expect, send)


def switch_root(expect, send, log):
    enter_desktop(expect, send)
    # UID 0 でも、起動されたシェルには認証用ドメインの読み取り権がない。
    line = b"su - root -c '/usr/bin/id; cat /root/probe; cat /etc/shadow'"
    prompt(expect, send, line, b"Password: ", b"root-test-only")
    expect(ROOT_ID)
    expect(b"\nprivileged read passed\r")
    expect(b"avc:  denied  { read }")
    expect(b"scontext=system_u:system_r:workload_t tcontext=system_u:object_r:shadow_t")
    expect(b"'/etc/shadow': Permission denied")
    expect(b"~ $ ")
    status(expect, send, 1)
    leave_desktop(expect, send)


def sudo(expect, send, log):
    enter_desktop(expect, send)
    shell(expect, send, b"cat /root/probe", b"Permission denied")

    # sudo は guest を認証する。正しいパスワードでも sudoers の照合が必要。
    question = b"[sudo] password for guest: "
    cases = (
        (b"/usr/bin/id", b"switch", b"sudo: 1 incorrect password attempt", 1),
        (b"/usr/bin/id", b"pacha", ROOT_ID, 0),
        (b"/bin/cat /root/probe", b"pacha", b"\nprivileged read passed\r", 0),
        (b"/bin/cat /etc/shadow", b"pacha", b"not allowed to execute '/bin/cat /etc/shadow'", 1),
        (b"/bin/sh -c id", b"pacha", b"not allowed to execute '/bin/sh -c id'", 1),
    )
    for command, password, message, code in cases:
        prompt(expect, send, b"sudo " + command, question, password)
        expect(message)
        expect(b"~ $ ")
        status(expect, send, code)

    shell(expect, send, b"sudo -n /usr/bin/id", b"sudo: a password is required")
    status(expect, send, 1)
    shell(expect, send, b"cat /root/probe", b"Permission denied")
    leave_desktop(expect, send)


def check_capabilities(expect, send, prefix, restricted=False):
    # login の上限だけを共有し、認証に使った権限は引き継がない。
    option = b"1" if restricted else b"0"
    shell(expect, send, prefix + b"/bin/login-check limits " + option)
    status(expect, send, 0)


def capsule_privileges(expect, send, log):
    enter_desktop(expect, send)
    check_capabilities(expect, send, b"")
    check_capabilities(expect, send, b"capsule run ")

    # 作成時と実行時のどちらで設定しても、別の Supervisor で解除されない。
    restricted = b"login-check no-new-privs capsule "
    shell(expect, send, restricted + b"create limited")
    status(expect, send, 0)
    check_capabilities(expect, send, b"capsule exec limited ", restricted=True)
    shell(expect, send, b"capsule destroy limited")

    shell(expect, send, b"capsule create peer")
    shell(expect, send, b"echo 'resources: {memory: 96MiB, kernel: 32MiB}' >box.yaml")
    shell(expect, send, b"capsule create -c /home/guest/box.yaml box")
    check_capabilities(expect, send, b"capsule exec box ")
    check_capabilities(expect, send, b"capsule exec box /bin/capsule run ")
    check_capabilities(expect, send, restricted + b"exec box ", restricted=True)
    check_capabilities(expect, send, b"capsule exec box ")

    start = len(log)
    shell(expect, send, b"capsule tree", "● Desktop".encode())
    for name in ("● peer", "● box"):
        if name.encode() not in log[start:]:
            raise RuntimeError(f"Missing Capsule {name}")

    # sudoers が許可したコマンドは UID 0 の所有対象だけを参照できる。
    shell(expect, send, b"capsule exec box /bin/capsule create guestonly")
    status(expect, send, 0)
    for command, marker in ((b"/usr/bin/id", ROOT_ID), (b"/bin/capsule tree", "● box".encode())):
        start = len(log)
        line = b"capsule exec box /bin/sh -c 'exec sudo " + command + b"'"
        prompt(expect, send, line, b"[sudo] password for guest: ", b"pacha")
        expect(marker)
        expect(b"~ $ ")
        if any(name in log[start:] for name in (b"guestonly", b"Desktop", b"peer")):
            raise RuntimeError("A privileged command listed another owner's Capsules")
        status(expect, send, 0)

    shell(expect, send, b"capsule destroy box")
    shell(expect, send, b"capsule destroy peer")
    status(expect, send, 0)

    # nosuid の環境では認証用ドメインに遷移できず、通常の UID が維持される。
    shell(expect, send, b"capsule run -c /dev.yaml /bin/sh -c 'sudo -n /usr/bin/id; id'",
          b"sudo: Permission denied", b"uid=1000(guest) gid=1000(guest)")
    leave_desktop(expect, send)


def retry(expect, send, log):
    attempts = ((b"missing", b"pacha"), (b"root", b"pacha"), (b"guest", b"wrong-test-password"))
    for user, password in attempts:
        authenticate(expect, send, user, password)
        expect(b"Login incorrect")
        if b"~ $ " in log or b"PAM open_session" in log:
            raise RuntimeError("Authentication failure started a session")

    authenticate(expect, send, b"guest", b"pacha")
    expect(b"PAM open_session guest /dev/pts/0")
    expect(b"~ $ ")
    shell(expect, send, b"login-check", b"Linux login credentials and terminal passed")
    send(b"exit\n")
    expect(b"PAM close_session guest /dev/pts/0")
    expect(b"login workload exited (0)")


def expired(expect, send, log):
    authenticate(expect, send, b"expired", b"pacha")
    expect(b"account has expired")
    expect(b"login workload exited (1)")
    if b"~ $ " in log or b"PAM open_session" in log:
        raise RuntimeError("Expired account started a session")


def denied_by_policy(expect, send, log):
    # 同じ利用者と正しいパスワードでも、PAM の account 設定で拒否できる。
    authenticate(expect, send, b"guest", b"pacha")
    expect(b"login workload exited (1)")
    if b"~ $ " in log or b"PAM open_session" in log:
        raise RuntimeError("Account policy did not prevent login")


def broken_shell(expect, send, log):
    authenticate(expect, send, b"guest", b"pacha")
    expect(b"PAM open_session guest /dev/pts/0")
    expect(b"Cannot execute /bin/missing-shell")
    expect(b"PAM close_session guest /dev/pts/0")
    if b"~ $ " in log:
        raise RuntimeError("Unexpected fallback shell")


def run(scenario, *options):
    def verify(expect, send, log):
        expect(b"SELinux: storage policy loaded, enforcing=1")
        scenario(expect, send, log)
        expect(b"sessiond: login session 1 terminated")
        # ユーザー名を含むプロンプトや OS 名との部分一致を避ける。
        secrets = (
            b"wrong-test-password", b"pacha\r", b"switch\r", b"root-test-only",
            b"$6$pachaTEST$", b"$6$pachaTarget$", b"$6$pachaTemporary$",
        )
        if any(secret in log for secret in secrets):
            raise RuntimeError("Authentication data appeared on the console")
        if b"Login check failed" in log:
            raise RuntimeError("Login probe failed")

    console = Path(__file__).with_name("console.py")
    command = [sys.executable, "-Bu", console, "--login", "--reuse", *options]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
        try:
            check(proc, verify)
        finally:
            if proc.poll() is None:
                proc.send_signal(2)
    print(f"Linux login {scenario.__name__} passed", flush=True)


if __name__ == "__main__":
    run(desktop)
    run(tester_capsules)
    run(switch_user)
    run(switch_root, "--test-pam", "su-root")
    run(sudo)
    run(capsule_privileges)
    run(retry, "--test-pam", "session")
    run(expired, "--test-pam", "session")
    run(denied_by_policy, "--test-pam", "deny")
    run(broken_shell, "--test-pam", "broken-shell")
