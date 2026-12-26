"""新ABI用の静的なセッション監督役を生成する。"""
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "root"))
import build as native


def link_supervisor(target):
    src = here / "src"
    modules = [
        src / "jobs.c",
        src / "terminal.c",
        src / "pty.c",
        src / "policy.c",
        src / "credentials.c",
        src / "capabilities.c",
        src / "exec.c",
        src / "fifo.c",
        src / "unix.c",
        src / "network.c",
        src / "sysv_shm.c",
        here.parent / "filed/src/client.c",
    ]
    native.link(src / "session.c", target, modules)


def supervisor(target):
    target.parent.mkdir(parents=True, exist_ok=True)
    with native.lock():
        native.prepare()
        link_supervisor(target)


if __name__ == "__main__":
    supervisor(Path(sys.argv[1]).resolve())
