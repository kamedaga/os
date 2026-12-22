"""PTY から login、su、sudo を操作し、認証とセッションの境界を確認する。"""
from pathlib import Path
import subprocess
import sys

from terminal_test import check

ROOT_ID = b"uid=0(root) gid=0(root) groups=0(root) context=system_u:system_r:workload_t"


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
    shell(expect, send, b"capsule run /bin/id", b"uid=1000(guest) gid=1000(guest)")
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


def switch_user(expect, send, log):
    enter_desktop(expect, send)

    # 呼び出し元のパスワードでは tester になれない。root はロック済み。
    for command in (b"su - tester -c id", b"su -c id"):
        prompt(expect, send, command, b"Password: ", b"pacha")
        expect(b"su: Authentication failure")
        expect(b"~ $ ")
        status(expect, send, 1)

    prompt(expect, send, b"su - tester", b"Password: ", b"switch")
    expect(b"~ $ ")
    shell(expect, send, b"/usr/bin/id",
          b"uid=1002(tester) gid=1002(tester) groups=1002(tester) context=system_u:system_r:workload_t")
    shell(expect, send, b"echo $USER $LOGNAME $HOME", b"tester tester /home/tester")
    shell(expect, send, b"pwd", b"\n/home/tester\r")
    shell(expect, send, b"cat /root/probe", b"Permission denied")
    shell(expect, send, b"exit 23")
    status(expect, send, 23)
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


def capsule_privileges(expect, send, log):
    enter_desktop(expect, send)
    shell(expect, send, b"capsule create peer")
    shell(expect, send, b"capsule create box")
    start = len(log)
    shell(expect, send, b"capsule tree", "● Desktop".encode())
    for name in ("● peer", "● box"):
        if name.encode() not in log[start:]:
            raise RuntimeError(f"Missing Capsule {name}")

    # PID 1 自身を置換し、特権 exec の後も同じ管理端と終了通知を使う。
    for command, result in (
        (b"/usr/bin/id", b"uid=0(root) gid=0(root)"),
        (b"/bin/capsule tree", "● box".encode()),
    ):
        start = len(log)
        line = b"capsule exec box /bin/sh -c 'exec sudo " + command + b"'"
        prompt(expect, send, line, b"[sudo] password for guest: ", b"pacha")
        expect(result)
        expect(b"workload exited (0)")
        expect(b"~ $ ")
        if any(name.encode() in log[start:] for name in ("● Desktop", "● peer")):
            raise RuntimeError("A privileged command could see outside its Capsule")
        status(expect, send, 0)

    # nosuid の環境では認証用ドメインに遷移できず、通常の UID が維持される。
    shell(expect, send, b"capsule run -c /dev.yaml /bin/sh -c 'sudo -n /usr/bin/id; id'",
          b"sudo: Permission denied", b"uid=1000(guest) gid=1000(guest)")
    shell(expect, send, b"capsule destroy box")
    shell(expect, send, b"capsule destroy peer")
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
    run(switch_user)
    run(switch_root, "--test-pam", "su-root")
    run(sudo)
    run(capsule_privileges)
    run(retry, "--test-pam", "session")
    run(expired, "--test-pam", "session")
    run(denied_by_policy, "--test-pam", "deny")
    run(broken_shell, "--test-pam", "broken-shell")
