#!/usr/bin/env python3
"""静的libcを作り、通常終了と保護違反を別々の初期ELFで検査する。"""
import os
from pathlib import Path
import re
import subprocess
import sys

port = Path(__file__).resolve().parents[1]
repo = port.parents[1]
output = repo / ".artifacts/musl-phase1"
os.environ.setdefault("CAPOS_TEST_OUT", str(output / "boot"))
sys.path.insert(0, str(repo / "kernel/tests/boot"))
import run


def check_exit(log, reclaimed=0):
    start = re.search(r"Memory: (\d+) free pages", log)
    end = re.search(r"User tasks finished, free pages=(\d+)", log)
    if not start or not end or int(start[1]) + reclaimed != int(end[1]) or "PANIC" in log:
        raise RuntimeError("Kernel did not reclaim the initial tasks")
    if "Starting the initial task\n" not in log or "failed" in log:
        raise RuntimeError("Initial program failed")


def check_main(log):
    check_exit(log)
    if "User fault" in log or "exited result=" in log:
        raise RuntimeError("Unexpected user exception or nonzero exit")
    expected = (r"Hello, PachaOS!\nstderr: online\nmalloc: 42\ncalloc and realloc passed\n"
                r"mmap: (0x[0-9a-f]+)\nnative libc passed\n")
    match = re.search(expected, log)
    if not match or not int(match[1], 16) or int(match[1], 16) % 4096:
        raise RuntimeError("Missing libc output or invalid mapping address")


def check_protection(log):
    check_exit(log)
    address = re.search(r"Testing write protection at (0x[0-9a-f]+)", log)
    fault = re.search(r"User fault thread=\d+ vector=0xe error=0x7\n" + run.timestamp +
                      r"  rip=0x[0-9a-f]+ cr2=(?P<cr2>0x[0-9a-f]+)", log)
    if not address or not fault or int(address[1], 16) != int(fault["cr2"], 16) or log.count("User fault") != 1:
        raise RuntimeError("Expected a user write fault at the protected page")
    # 子と、その終了値を引き継いだローダーを両方検査する。
    if re.findall(r"exited result=(-?\d+)", log) != ["-11", "-11"]:
        raise RuntimeError("Unexpected protection test exit status")


def build(name):
    elf = output / (name + ".elf")
    env = dict(os.environ, PACHAOS_MUSL_LIBC_DIR=str(output / "libc"),
               PACHAOS_MUSL_APP_SOURCE=str(port / "smoke" / (name + ".c")),
               PACHAOS_MUSL_STATIC_PIE="0", PACHAOS_MUSL_EXTRA_CFLAGS="-Werror -fno-builtin")
    subprocess.run(["bash", port / "build/build-smokes.sh", elf], env=env, check=True)
    return run.build(False, smoke=False, initial_elf=elf)


if __name__ == "__main__":
    output.mkdir(parents=True, exist_ok=True)
    with (output / "build.log").open("w") as log:
        status = subprocess.run(["bash", port / "build/build-libc.sh", output / "libc"],
                                stdout=log, stderr=subprocess.STDOUT)
    if status.returncode:
        raise SystemExit(f"libc build failed, see {log.name}")
    program = build("initial")
    for cpus, cpu in [(1, "max"), (2, "qemu64"), (4, "max")]:
        run.boot(*program, cpu, 256, cpus=cpus, check_program=check_main)
    run.boot(*build("protection"), "max", 256, cpus=2, check_program=check_protection)
