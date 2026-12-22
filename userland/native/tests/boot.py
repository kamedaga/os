"""通常の初期Taskと、子サービスを起動できる初期Taskの両方を検査する。"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

tests = Path(__file__).resolve().parent
native = tests.parent
root = native.parents[1]
out = root / ".artifacts/native-libs"
sdk = out / "sdk"
musl = root / "musl/pachaos/build"
os.environ.setdefault("CAPOS_TEST_OUT", str(out / "boot"))
sys.path.insert(0, str(root / "musl/pachaos/smoke"))
from boot import check_exit, run


def build():
    out.mkdir(parents=True, exist_ok=True)
    with (out / "libc.log").open("w") as log:
        subprocess.run(["bash", musl / "build-libc.sh", out / "libc"], check=True,
                       stdout=log, stderr=subprocess.STDOUT)
    subprocess.run(["cmake", "-S", native, "-B", out / "build", "-G", "Ninja",
                    "-DCMAKE_C_COMPILER=clang", f"-DCMAKE_INSTALL_PREFIX={sdk}"], check=True)
    subprocess.run(["cmake", "--build", out / "build", "--target", "install"], check=True)
    service = out / "service.elf"
    assembly = out / "embed.s"
    assembly.write_text('.section .rodata\n.balign 8\n.global service, service_end\n'
                        f'service:\n.incbin "{service}"\nservice_end:\n')
    libs = [sdk / "lib" / f"lib{name}.a" for name in ("capsule", "ipc", "pacha")]
    for program in ("service", "supervisor", "nested"):
        inputs = libs
        if program != "service":
            obj = out / "embed.o"
            subprocess.run(["clang", "-target", "x86_64-linux-musl", "-c", assembly, "-o", obj], check=True)
            inputs = [obj, *libs]
        env = dict(os.environ, PACHAOS_MUSL_APP_SOURCE=str(tests / (program + ".c")),
                   PACHAOS_MUSL_LIBC_DIR=str(out / "libc"),
                   PACHAOS_MUSL_EXTRA_INCLUDE_DIRS=str(sdk / "include"),
                   PACHAOS_MUSL_EXTRA_LINK_INPUTS=" ".join(map(str, inputs)),
                   PACHAOS_MUSL_EXTRA_CFLAGS="-Werror", PACHAOS_MUSL_STATIC_PIE="0",
                   PACHAOS_MUSL_EXTRA_SOURCES="")
        subprocess.run(["bash", musl / "build-smokes.sh", out / (program + ".elf")],
                       check=True, env=env)


def verify(log, supervisor):
    check_exit(log)
    expected = "IPC and capability transfer passed" if supervisor else "Spawn denied"
    # 開始前に停止できた子はThreadの終了行を出さない。監督役の異常終了は許容しない。
    results = re.findall(r"Thread [0-9]+ exited result=(-?[0-9]+)", log)
    allowed = (["73"], ["41", "73"]) if supervisor else ([],)
    if results not in allowed:
        raise RuntimeError(f"Unexpected task exits: {results}")
    if "User fault" in log or expected not in log or "FD cleanup passed" not in log:
        raise RuntimeError("Unexpected native service output")


def verify_nested(log):
    check_exit(log)
    if ("Nested Capsule cleanup passed" not in log or "Check failed" in log or
            "all service FDs released" not in log or "root: nested ready" not in log):
        raise RuntimeError(log[-1400:])


if __name__ == "__main__":
    build()
    elf = out / "supervisor.elf"
    ordinary = out / "ordinary.elf"
    shutil.copyfile(elf, ordinary)
    image = run.build(False, smoke=False, initial_elf=ordinary)
    run.boot(*image, "max", 256, cpus=1, check_program=lambda log: verify(log, supervisor=False))
    image = run.build(False, smoke=False, initial_elf=elf, supervisor=True)
    for cpus in (1, 2, 4):
        run.boot(*image, "max", 256, cpus=cpus,
                 check_program=lambda log: verify(log, supervisor=True))
    image = run.build(False, smoke=False, profile=tests / "nested.toml")
    for cpus in (1, 2, 4):
        run.boot(*image, "max", 256, cpus=cpus, check_program=verify_nested)
