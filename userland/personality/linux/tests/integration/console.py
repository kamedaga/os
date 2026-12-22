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


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--login", action="store_true", help="Start Linux login on the Desktop PTY")
    parser.add_argument("--reuse", action="store_true", help="Boot the last console image")
    test = parser.add_mutually_exclusive_group()
    test.add_argument("--test-nosuid", action="store_true", help="Use a temporary set-ID fixture")
    test.add_argument("--test-pam", choices=("session", "broken-shell", "deny", "su-root"),
                      help="Use a temporary login test disk")
    args = parser.parse_args()
    if args.test_nosuid and (not args.reuse or args.login):
        parser.error("--test-nosuid requires --reuse without --login")
    if args.test_pam and not (args.reuse and args.login):
        parser.error("--test-pam requires --login --reuse")
    return args


# 起動イメージと rootfs は同じ構成の組で再利用する。
options = arguments() if __name__ == "__main__" else None
output = Path(os.environ.get("CAPOS_TEST_OUT", artifacts / "phase3-root/console-boot"))
if options and options.login:
    output /= "login"
os.environ["CAPOS_TEST_OUT"] = str(output)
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
                    if not ready and (b"Two shells ready" in tail or b"Desktop terminal ready" in tail):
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


def start(args):
    if not args.reuse:
        (image, _), devices = prepare(interactive=True, login=args.login)
        interact(image, devices)
        return

    image = run.out / "launch.img"
    folder = "linux-login" if args.login else "linux-console"
    disk = boot["build"].out / folder / "fixture.img"
    if not image.is_file() or not disk.is_file():
        raise SystemExit("Run without --reuse to build this console image first")
    if not args.test_nosuid and not args.test_pam:
        interact(image, boot["disk"].arguments(disk))
        return

    with tempfile.TemporaryDirectory() as directory:
        copy = Path(directory) / "test.img"
        shutil.copyfile(disk, copy)
        if args.test_pam:
            import login_fixture
            commands = login_fixture.instrument(Path(directory), args.test_pam)
            boot["disk"].edit_ext4(copy, commands)
        else:
            boot["install_privileges"](copy, console=True)
        interact(image, boot["disk"].arguments(copy))


if __name__ == "__main__":
    start(options)
