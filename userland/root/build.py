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
        extra = [*extra, here.parent / "filed/src/client.c", musl.parent / "syscall/files.c"]
    libs = [sdk / "lib" / f"lib{name}.a" for name in ("capsule", "ipc", "pacha")]
    env = dict(os.environ, PACHAOS_MUSL_APP_SOURCE=str(source),
               PACHAOS_MUSL_LIBC_DIR=str(out / "libc"),
               PACHAOS_MUSL_EXTRA_INCLUDE_DIRS=" ".join(map(str, [sdk / "include", here, *includes])),
               PACHAOS_MUSL_EXTRA_LINK_INPUTS=" ".join(map(str, [*objects, *libs])),
               PACHAOS_MUSL_EXTRA_CFLAGS=" ".join(["-Werror", *flags]), PACHAOS_MUSL_STATIC_PIE="0",
               PACHAOS_MUSL_EXTRA_SOURCES=" ".join(map(str, extra)))
    subprocess.run(["bash", musl / "build-smokes.sh", target], cwd=repo, env=env,
                   check=True, stdout=subprocess.DEVNULL)


def build(plan, target):
    images = {}
    for path in plan.images.values():
        if path in images:
            continue
        if path.suffix == ".c":
            binary = out / f"service-{len(images)}.elf"
            link(path, binary)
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
