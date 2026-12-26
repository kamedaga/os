"""Run after building the native SDK with the CLI integration test."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import time

here = Path(__file__).resolve().parent
repo = here.parents[3]
out = repo / ".artifacts/primitives"
out.mkdir(exist_ok=True, parents=True)
os.environ["CAPOS_TEST_OUT"] = str(out)
sys.path.insert(0, str(repo / "userland/personality/linux/tests/integration"))
import console

build = console.boot["build"]
run = console.run
worker = out / "worker.elf"
parent = out / "parent.elf"
with build.lock():
    build.link(here / "worker.c", worker)
    asm = out / "embed.s"
    asm.write_text('.section .rodata\n.balign 8\n.global service, service_end\n'
                   f'service:\n.incbin "{worker}"\nservice_end:\n')
    obj = out / "embed.o"
    subprocess.run(["clang", "-c", asm, "-o", obj], check=True)
    build.link(here / "parent.c", parent, objects=[obj])
image, _ = run.build(False, smoke=False, initial_elf=parent, supervisor=True)
for i in range(1, 4):
    for count in (1, 2, 4):
        variables = out / "vars.fd"
        shutil.copyfile(run.ovmf / "OVMF_VARS_4M.fd", variables)
        serial = out / f"boot-{i}-{count}.log"
        cmd = [run.qemu, "-machine", "q35,accel=kvm,kernel-irqchip=split",
               "-cpu", "host", "-m", "2048M", "-smp", str(count), "-display", "none",
               "-nic", "none", "-no-reboot", "-monitor", "none",
               "-drive", f"if=pflash,format=raw,readonly=on,file={run.ovmf}/OVMF_CODE_4M.fd",
               "-drive", f"if=pflash,format=raw,file={variables}",
               "-drive", f"if=virtio,format=raw,snapshot=on,file={image}",
               "-serial", f"file:{serial}"]
        serial.write_text("")
        with subprocess.Popen(cmd) as guest:
            try:
                until = time.monotonic() + 20
                while time.monotonic() < until and guest.poll() is None:
                    if b"User tasks finished" in serial.read_bytes():
                        break
                    time.sleep(0.05)
            finally:
                guest.terminate()
        log = serial.read_text(errors="replace")
        if log.count("WATCH ") != 14 or log.count("NS ") != (8 if count == 1 else 16) or "PRIMITIVES_DONE" not in log or "User tasks finished" not in log:
            raise RuntimeError(log[-1000:])
        for line in log.splitlines():
            if line.startswith("WATCH "):
                print(i, count, line, flush=True)
            if line.startswith("NS "):
                print(i, count, *line.split()[1:], flush=True)
