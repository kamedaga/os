"""構成に含まれるサービスを独立リンクし、静的root ELFを生成する。"""
import argparse
import fcntl
import os
from pathlib import Path
import shutil
import subprocess
import sys

from compile import emit, parse

here = Path(__file__).resolve().parent
repo = here.parents[1]
out = repo / ".artifacts/phase3-root"
sdk = out / "sdk"
musl = repo / "musl/pachaos/build"


def prepare():
    with (out / "build.log").open("w") as log:
        for command in [
            ["bash", musl / "build-libc.sh", out / "libc"],
            ["cmake", "-S", here.parent / "native", "-B", out / "build", "-G", "Ninja",
             "-DCMAKE_C_COMPILER=clang", f"-DCMAKE_INSTALL_PREFIX={sdk}"],
            ["cmake", "--build", out / "build", "--target", "install"],
        ]:
            subprocess.run(command, check=True, cwd=repo, stdout=log, stderr=subprocess.STDOUT)


def link(source, target, extra=(), objects=(), includes=(), *, files=False, flags=()):
    if files:
        protocol = repo / "kobox2/protocol"
        owner = here.parent / "kobox2_owner"
        includes = [*includes, protocol / "include", protocol / "generated/include"]
        extra = [*extra, here.parent / "filed/src/client.c", here.parent / "filed/src/direct.c",
                 *(musl.parent / "syscall" / name for name in ("files.c", "file_queue.c", "file_map.c")),
                 here.parent / "kobox2_adapter/ipc.c", owner / "fs_channel.c", owner / "storage_queue.c",
                 protocol / "arch/x86_64/virtqueue_atomic.c",
                 *(protocol / "src" / name for name in ("filesystem.c", "protocol.c",
                   "virtqueue.c", "virtqueue_memory.c", "sha256.c"))]
    libs = [sdk / "lib" / f"lib{name}.a" for name in ("capsule", "ipc", "pacha")]
    env = dict(os.environ, PACHAOS_MUSL_APP_SOURCE=str(source),
               PACHAOS_MUSL_LIBC_DIR=str(out / "libc"),
               PACHAOS_MUSL_EXTRA_INCLUDE_DIRS=" ".join(map(str, [sdk / "include", here, *includes])),
               PACHAOS_MUSL_EXTRA_LINK_INPUTS=" ".join(map(str, [*objects, *libs])),
               PACHAOS_MUSL_EXTRA_CFLAGS=" ".join(["-Werror", *flags]), PACHAOS_MUSL_STATIC_PIE="0",
               PACHAOS_MUSL_EXTRA_SOURCES=" ".join(map(str, extra)))
    subprocess.run(["bash", musl / "build-smokes.sh", target], cwd=repo, env=env,
                   check=True, stdout=subprocess.DEVNULL)


def uses_files(plan, service):
    for edge in plan.services[service].get("uses", []):
        name = edge["from"]
        provider = plan.services[name.split(".")[0]]
        if provider["provides"][plan.ports[name]].get("file_manager"):
            return True
    return False


def build(plan, target):
    images = {}
    for path in plan.images.values():
        if path in images:
            continue
        if path.suffix == ".c":
            binary = out / f"service-{len(images)}.elf"
            needs_files = any(uses_files(plan, service)
                              for service, image in plan.images.items() if image == path)
            link(path, binary, files=needs_files)
        else:
            binary = path
        images[path] = binary
    emit(plan, images, out)
    obj = out / "images.o"
    subprocess.run(["clang", "-target", "x86_64-linux-musl", "-c", out / "images.s", "-o", obj], check=True)
    link(here / "main.c", out / "root.elf",
         [here / "grants.c", here / "session.c", here / "service.c", here.parent / "filed/src/client.c", out / "services.c"], [obj])
    if target.resolve() != out / "root.elf":
        shutil.copy(out / "root.elf", target)


def lock():
    out.mkdir(parents=True, exist_ok=True)
    handle = (out / "build.lock").open("a")
    fcntl.flock(handle, fcntl.LOCK_EX)
    return handle


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--profile", type=Path, default=here / "profiles/default.toml")
    parser.add_argument("target", type=Path, nargs="?", default=out / "root.elf")
    args = parser.parse_args()
    try:
        plan = parse(args.profile.resolve())
        with lock():
            prepare()
            build(plan, args.target)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        sys.exit(f"{args.profile}: {exc} (build log: {out}/build.log)")
