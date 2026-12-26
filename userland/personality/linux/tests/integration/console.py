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


def forward(value):
    match = re.fullmatch(r"(tcp|udp):(\d+):(\d+)", value)
    if not match or any(not 1 <= int(port) <= 65535 for port in match.groups()[1:]):
        raise argparse.ArgumentTypeError("expected tcp|udp:HOST_PORT:GUEST_PORT")
    protocol, host, guest = match.groups()
    return f",hostfwd={protocol}:127.0.0.1:{host}-:{guest}"


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--network", action="store_true", help="Attach virtio-net and start netd")
    parser.add_argument("--forward", action="append", type=forward, default=[],
                        help="Forward tcp|udp:HOST_PORT:GUEST_PORT from host loopback")
    parser.add_argument("--hwsim", action="store_true", help="Boot the virtual Wi-Fi test fixture")
    parser.add_argument("--login", action="store_true", help="Start Linux login on the Desktop PTY")
    parser.add_argument("--build-only", action="store_true", help="Prepare the image without starting QEMU")
    parser.add_argument("--trace-test-nic", action="store_true",
                        help="Capture packet headers on the disposable VPN test NIC")
    parser.add_argument("--reuse", action="store_true", help="Boot the last console image")
    test = parser.add_mutually_exclusive_group()
    test.add_argument("--cli", action="store_true", help="Boot a network login with Alpine CLI tools")
    test.add_argument("--clang", action="store_true", help="Boot a network login with the Alpine C toolchain")
    test.add_argument("--wireguard", type=Path, metavar="FILE.conf",
                      help="Boot the network login image with a temporary IPv4 VPN profile")
    test.add_argument("--test-vpn", type=Path, help="Use disposable VPN peers and keys")
    test.add_argument("--test-ssh", type=Path, help="Run the isolated guest SSH server with disposable keys")
    test.add_argument("--test-network", type=Path, help="Use disposable network test keys")
    test.add_argument("--test-nosuid", action="store_true", help="Use a temporary set-ID fixture")
    test.add_argument("--test-pam", choices=("session", "broken-shell", "deny", "su-root"),
                      help="Use a temporary login test disk")
    args = parser.parse_args()
    if args.trace_test_nic and not args.test_vpn:
        parser.error("--trace-test-nic requires --test-vpn")
    if args.clang or args.cli:
        args.network = args.login = True
    if args.wireguard:
        if args.build_only or args.hwsim:
            parser.error("--wireguard requires the existing virtio-net login image")
        args.network = args.login = args.reuse = True
    if args.build_only and args.reuse:
        parser.error("--build-only and --reuse are mutually exclusive")
    if args.hwsim:
        if args.login or args.test_nosuid:
            parser.error("--hwsim requires the isolated test console")
        args.network = True
    if args.test_ssh and not (args.network and args.login and (args.build_only or args.reuse)):
        parser.error("--test-ssh requires --network --login and either --build-only or --reuse")
    if args.forward and not args.network:
        parser.error("--forward requires --network")
    if (args.test_network or args.test_vpn) and not (args.reuse and args.network and args.login):
        parser.error("--test-network and --test-vpn require --network --login --reuse")
    if args.test_nosuid and (not args.reuse or args.login):
        parser.error("--test-nosuid requires --reuse without --login")
    if args.test_pam and not (args.reuse and args.login):
        parser.error("--test-pam requires --login --reuse")
    return args


# 起動イメージと rootfs は同じ構成の組で再利用する。
options = arguments() if __name__ == "__main__" else None
output = Path(os.environ.get("CAPOS_TEST_OUT", artifacts / "phase3-root/console-boot"))
if options and options.hwsim:
    output /= "hwsim"
    os.environ["KOBOX_NETWORK_PACKAGE"] = str(artifacts / "kobox2-network-hwsim")
    os.environ["KOBOX_WIFI_PACKAGE"] = str(artifacts / "kobox2-wifi-production")
elif options and options.network:
    if options.clang or options.cli:
        output /= "cli" if options.cli else "clang"
    elif options.test_ssh:
        output /= "ssh"
    else:
        output /= "network-login" if options.login else "network"
    os.environ.setdefault("KOBOX_NETWORK_PACKAGE", str(artifacts / "kobox2-network-production"))
elif options and options.login:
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
    network = ["-nic", "none"]
    if options and options.network:
        uplink = "user,id=uplink" + "".join(options.forward)
        network = ["-netdev", uplink, "-device",
                   "virtio-net-pci,disable-legacy=on,iommu_platform=on,netdev=uplink,addr=05.0"]
    if options and options.trace_test_nic:
        # 試験用ゲストの NIC だけを対象にし、DNS の質問を含む先頭部分を記録する。
        capture = str(options.test_vpn / "nic.pcap").replace(",", ",,")
        network.extend(["-object", f"filter-dump,id=testnic,netdev=uplink,maxlen=128,file={capture}"])
    memory = "2048M" if options and (options.clang or options.cli) else "1024M"
    command = [
        run.qemu, "-machine", f"q35,accel={accel}", "-cpu", "host" if kvm else "max",
        "-m", memory, "-smp", "2", "-display", "none", *network, "-no-reboot",
        "-drive", f"if=pflash,format=raw,readonly=on,file={run.ovmf}/OVMF_CODE_4M.fd",
        "-drive", f"if=pflash,format=raw,file={variables}",
        "-drive", f"if=virtio,format=raw,snapshot=on,file={image}",
        "-serial", f"file:{serial}", "-monitor", "none",
        "-chardev", "stdio,id=keys,signal=off", "-device", "pci-serial,chardev=keys",
        *devices,
    ]
    print(f"Starting QEMU ({accel}). Press Ctrl+] then q to stop.", flush=True)
    env = dict(os.environ, TMPDIR=str(work)) if options and options.wireguard else None
    with serial.open("rb") as log, subprocess.Popen(command, stdin=subprocess.PIPE, env=env) as proc:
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
        (image, _), devices = prepare(interactive=True, login=args.login, hwsim=args.hwsim,
                                      ssh=bool(args.test_ssh), clang=args.clang, cli=args.cli)
        if args.build_only:
            return
        interact(image, devices)
        return

    image = run.out / "launch.img"
    folder = "linux-login" if args.login else "linux-console"
    if args.network:
        folder = "linux-network-login" if args.login else "linux-network"
    if args.hwsim:
        folder = "linux-hwsim"
    if args.test_ssh:
        folder = "linux-ssh"
    if args.clang or args.cli:
        folder = "linux-cli" if args.cli else "linux-clang"
    disk = boot["build"].out / folder / "fixture.img"
    if not image.is_file() or not disk.is_file():
        if args.wireguard:
            raise SystemExit("Build the console first with --network --login --build-only")
        raise SystemExit("Run without --reuse to build this console image first")
    if args.wireguard:
        import wireguard_console
        with wireguard_console.workspace(args.wireguard, disk, boot["disk"]) as (work, devices):
            run_console(image, devices, work)
        return
    if not (args.test_nosuid or args.test_pam or args.test_network or args.test_vpn or args.test_ssh):
        interact(image, boot["disk"].arguments(disk))
        return

    with tempfile.TemporaryDirectory() as directory:
        copy = Path(directory) / "test.img"
        shutil.copyfile(disk, copy)
        if args.test_vpn:
            import vpn_fixture
            commands = vpn_fixture.instrument(args.test_vpn, disk.parent / "fixture")
            boot["disk"].edit_ext4(copy, commands)
        elif args.test_ssh:
            import ssh_fixture
            boot["disk"].edit_ext4(copy, ssh_fixture.instrument(args.test_ssh))
        elif args.test_network:
            import network_fixture
            commands = network_fixture.instrument(args.test_network)
            boot["disk"].edit_ext4(copy, commands)
        elif args.test_pam:
            import login_fixture
            commands = login_fixture.instrument(Path(directory), args.test_pam)
            boot["disk"].edit_ext4(copy, commands)
        else:
            boot["install_privileges"](copy, console=True)
        interact(image, boot["disk"].arguments(copy))


if __name__ == "__main__":
    start(options)
