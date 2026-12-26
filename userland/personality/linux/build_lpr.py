"""新ABI用LPRをnative libcと既存の命令デコーダにリンクする。"""
from pathlib import Path
import sys
import struct

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parents[1] / "root"))
import build as native_build


def add_decoder(native, sources):
    """FileD と LPR で同じ命令検査と書き換え規則を使う。"""
    filed = here.parents[1] / "filed"
    zy = native.repo / ".artifacts/third_party/zydis-v4.1.1/tree"
    if not (zy / "src/Decoder.c").is_file():
        raise RuntimeError("Build the zydis_source recipe first")
    sources.extend([here / "decoder/patch_scan.c", here / "decoder/segment.c", filed / "src/code_ranges.c"])
    sources.extend(zy / "src" / name for name in ("Decoder.c", "DecoderData.c", "SharedData.c"))
    includes = [filed / "include", zy / "include", zy / "src", zy / "dependencies/zycore/include"]
    flags = ["-DZYDIS_STATIC_BUILD", "-DZYDIS_MINIMAL_MODE",
             "-DZYDIS_DISABLE_ENCODER", "-DZYDIS_DISABLE_FORMATTER",
             "-DZYDIS_DISABLE_SEGMENT", "-DZYAN_NO_LIBC"]
    return includes, flags


def link(native, target, extra=()):
    modules = (
        "seccomp", "capsule", "image", "exec", "process", "threads", "signals", "credentials", "resources", "zpoline",
        "memory", "locked", "shm", "memfd", "virtual", "metadata", "xattr", "tty_label", "inherit", "inotify",
        "nodes", "drm", "input", "input_nodes", "seat", "statistics", "cgroup", "procfs", "files", "streams", "fifo", "unix", "network", "socket_io", "rights", "poll", "epoll", "terminal",
    )
    sources = [here / "src" / f"{name}.c" for name in modules]
    sources.extend([here / "src/gate.S", here / "runtime/lpr_seccomp_bpf.c"])
    includes, flags = add_decoder(native, sources)
    includes.append(here.parents[1] / "gpud/include")
    includes.append(here.parents[1] / "inputd/include")
    flags.extend(["-idirafter", str(here.parents[1] / "libipc/include")])
    native.link(here / "src/entry.c", target, [*sources, *extra], files=True,
                includes=includes, flags=flags)
    # PKU は命令フェッチを制限しない。実行可能な native 領域にも
    # 任意のオフセットから鍵を変更できるバイト列を置かない。
    image = Path(target).read_bytes()
    offset, = struct.unpack_from("<Q", image, 32)
    stride, count = struct.unpack_from("<HH", image, 54)
    for index in range(count):
        kind, flags, start, _, _, size = struct.unpack_from("<IIQQQQ", image, offset + index * stride)
        if kind == 1 and flags & 1 and b"\x0f\x01\xef" in image[start:start + size]:
            raise RuntimeError("WRPKRU in executable LPR segment")


if __name__ == "__main__":
    with native_build.lock():
        native_build.prepare()
        link(native_build, native_build.out / "lpr.elf")
