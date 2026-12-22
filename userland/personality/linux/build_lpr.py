"""新ABI用LPRをnative libcと既存の命令デコーダにリンクする。"""
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parents[1] / "root"))
import build as native_build


def link(native, target, extra=()):
    filed = here.parents[1] / "filed"
    zy = native.repo / ".artifacts/third_party/zydis-v4.1.1/tree"
    if not (zy / "src/Decoder.c").is_file():
        raise RuntimeError("Build the zydis_source recipe first")
    modules = (
        "capsule", "image", "exec", "process", "threads", "signals", "credentials", "resources", "traps",
        "memory", "locked", "shm", "memfd", "virtual", "metadata", "xattr", "tty_label", "inherit", "inotify",
        "nodes", "statistics", "procfs", "files", "streams", "fifo", "unix", "rights", "poll", "epoll", "terminal",
    )
    sources = [here / "src" / f"{name}.c" for name in modules]
    sources.extend([here / "decoder/patch_scan.c", filed / "src/code_ranges.c", *extra])
    sources.extend(zy / "src" / name for name in ("Decoder.c", "DecoderData.c", "SharedData.c"))
    native.link(here / "src/entry.c", target, sources, files=True,
                includes=[filed / "include", zy / "include", zy / "src", zy / "dependencies/zycore/include"],
                flags=["-DLPR_TRAP_ENTRY", "-DZYDIS_STATIC_BUILD", "-DZYDIS_MINIMAL_MODE",
                       "-DZYDIS_DISABLE_ENCODER", "-DZYDIS_DISABLE_FORMATTER",
                       "-DZYDIS_DISABLE_SEGMENT", "-DZYAN_NO_LIBC"])


if __name__ == "__main__":
    with native_build.lock():
        native_build.prepare()
        link(native_build, native_build.out / "lpr.elf")
