"""Boot one disposable CLI image with either OS, using the same NVMe device."""
import os
from pathlib import Path
import shutil
import subprocess
import sys

here = Path(__file__).resolve().parent
repo = here.parents[5]
sys.path.insert(0, str(here.parent))
base = repo / ".artifacts/phase3-root"
d = repo / ".artifacts/compare"
gate = "--gate" in sys.argv
image = d / ("gate.img" if gate else "cli.img")
os.environ["CAPOS_TEST_OUT"] = str(base / "console-boot/cli")
import console
disk = console.boot["disk"]
mode = sys.argv[1]
if mode == "prepare":
    shutil.copyfile(base / "linux-cli/fixture.img", image)
    program = d / "bench"
    if gate:
        program = d / "gate"
        subprocess.run(["musl-gcc", "-O2", "-Wall", "-Werror", "-static", "-pthread",
                        repo / "userland/native/tests/primitives/gate.c", "-o", program], check=True)
    disk.edit_ext4(image, [f"write {program} /bench", f"write {here}/workloads /workloads",
                          "set_inode_field /bench uid 0", "set_inode_field /bench gid 0"])
elif mode == "linux":
    subprocess.run([console.run.qemu, "-machine", "q35,accel=kvm,kernel-irqchip=split",
                    "-cpu", "host", "-m", "2048M", "-smp", "2", "-display", "none",
                    "-nic", "none", "-no-reboot", "-monitor", "none", "-serial", "stdio",
                    "-kernel", d / "linux/boot/vmlinuz-virt", "-initrd", d / "initrd",
                    "-append", "console=ttyS0 quiet panic=1 intel_iommu=on",
                    *disk.arguments(image)], check=True)
elif mode == "console":
    sys.argv = [sys.argv[0], "--cli", "--reuse"]
    console.options = console.arguments()
    console.interact(base / "console-boot/cli/launch.img", disk.arguments(image))
elif mode == "pacha":
    from login_test import enter_desktop, leave_desktop, check
    def test(expect, send, log):
        expect(b"SELinux: storage policy loaded, enforcing=1")
        enter_desktop(expect, send)
        send(b"/bench\n")
        expect(b"~ $ ")
        sys.stdout.buffer.write(log)
        sys.stdout.flush()
        if b"BENCH_DONE" not in log:
            raise RuntimeError("benchmark failed")
        leave_desktop(expect, send)
    with subprocess.Popen([sys.executable, "-Bu", __file__, "console", *sys.argv[2:]],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as p:
        try:
            check(p, test)
        finally:
            if p.poll() is None:
                p.send_signal(2)
else:
    raise SystemExit("expected prepare, linux or pacha")
