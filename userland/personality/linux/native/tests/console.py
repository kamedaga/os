"""QEMUの独立したPCI UARTにホスト端末からバイト単位で入力する。"""
import argparse
import os
import re
import runpy
from pathlib import Path
import select
import shutil
import subprocess
import sys
import time
import tempfile
import termios
import tty

repo = Path(__file__).resolve().parents[5]
artifacts = repo / ".artifacts"
os.environ.setdefault("CAPOS_TEST_OUT", str(artifacts / "phase3-root/console-boot"))
package = artifacts / "ns-storage/pci-package"
if not (package / "manifest.bin").is_file():
    package = artifacts / "native-pkg/pci-package"
os.environ.setdefault("KOBOX_STORAGE_PACKAGE", str(package))
roots = list(artifacts.glob("pine2-base-root.*"))
if len(roots) == 1:
    os.environ.setdefault("LPR_ALPINE", str(roots[0]))

boot = runpy.run_path(str(Path(__file__).with_name("boot.py")))
prepare, run = boot["prepare"], boot["run"]


def interact(image, devices):
    # 同時に起動した別のQEMUのログとUEFI変数を上書きしない。
    with tempfile.TemporaryDirectory(dir=run.out, prefix="console-") as work:
        run_console(image, devices, Path(work))


def run_console(image, devices, work):
    variables = work / "console.fd"
    shutil.copyfile(run.ovmf / "OVMF_VARS_4M.fd", variables)
    serial = work / "console.log"
    serial.write_bytes(b"")
    kvm = os.access("/dev/kvm", os.R_OK | os.W_OK)
    accel = "kvm,kernel-irqchip=split" if kvm else "tcg"
    command = [
        run.qemu, "-machine", f"q35,accel={accel}", "-cpu", "host" if kvm else "max",
        "-m", "1024M", "-smp", "2", "-display", "none", "-nic", "none", "-no-reboot",
        "-drive", f"if=pflash,format=raw,readonly=on,file={run.ovmf}/OVMF_CODE_4M.fd",
        "-drive", f"if=pflash,format=raw,file={variables}",
        "-drive", f"if=virtio,format=raw,snapshot=on,file={image}",
        "-serial", f"file:{serial}", "-monitor", "none",
        "-chardev", "stdio,id=keys,signal=off", "-device", "pci-serial,chardev=keys",
        *devices,
    ]
    print(f"Starting QEMU ({accel}). Press Ctrl+] then q to stop.", flush=True)
    with serial.open("rb") as log, subprocess.Popen(command, stdin=subprocess.PIPE) as proc:
        tail = b""
        ready = eof = False
        saved = None
        try:
            while proc.poll() is None:
                chunk = log.read()
                if chunk:
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
                    tail = (tail + chunk)[-4096:]
                    if re.search(rb"\[\d+\.\d+\] User tasks finished, free pages=\d+\r?\n", tail):
                        return
                    if not ready and (b"PANIC" in tail or b"Initial ELF launch failed" in tail):
                        raise SystemExit("Guest boot failed")
                    if not ready and (b"Two shells ready" in tail or b"Desktop shell ready" in tail):
                        ready = True
                        if sys.stdin.isatty():
                            saved = termios.tcgetattr(sys.stdin)
                            tty.setraw(sys.stdin, termios.TCSANOW)
                if not ready or eof:
                    time.sleep(0.02)
                    continue
                if select.select([sys.stdin], [], [], 0.02)[0]:
                    data = os.read(sys.stdin.fileno(), 4096)
                    if not data:
                        eof = True
                        data = b"\x1dq"
                    proc.stdin.write(data)
                    proc.stdin.flush()
            raise SystemExit(f"QEMU exited ({proc.returncode})")
        except KeyboardInterrupt:
            pass
        finally:
            if saved is not None:
                termios.tcsetattr(sys.stdin, termios.TCSANOW, saved)
            if proc.poll() is None:
                proc.terminate()
                proc.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reuse", action="store_true", help="Boot the last console image")
    args = parser.parse_args()
    if args.reuse:
        image = run.out / "launch.img"
        disk = boot["build"].out / "linux-console/fixture.img"
        if not image.is_file() or not disk.is_file():
            parser.error("Run without --reuse to build the console image first")
        devices = boot["disk"].arguments(disk)
    else:
        (image, _), devices = prepare(interactive=True)
    interact(image, devices)
