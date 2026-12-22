"""新ABI用の静的なセッション監督役を生成する。"""
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "root"))
import build as native


def supervisor(target):
    target.parent.mkdir(parents=True, exist_ok=True)
    with native.lock():
        native.prepare()
        native.link(here / "src/session.c", target, [here / "src/jobs.c", here / "src/credentials.c", here / "src/fifo.c", here / "src/unix.c", here / "src/sysv_shm.c"])


if __name__ == "__main__":
    supervisor(Path(sys.argv[1]).resolve())
