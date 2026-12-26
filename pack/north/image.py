"""North Linux のインストール用ツリーを丸ごと収録し、同じ GPT を QEMU で起動する。"""
import argparse
import filecmp
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import tomllib
import uuid


here = Path(__file__).resolve().parent
repo = here.parents[1]
userland = repo / "userland"
artifacts = repo / ".artifacts"
MiB = 1024 * 1024
system_files = (
    "usr/lib/os-release", "usr/lib/systemd/systemd", "usr/sbin/lightdm", "usr/bin/xfce4-session",
    "usr/bin/north-hub", "usr/bin/north-paint-pro", "usr/lib/north/firstboot.py",
    "etc/lightdm/lightdm.conf.d/90-north.conf", "etc/systemd/system/lightdm.service.d/north.conf",
    "etc/systemd/system/north-firstboot.service", "etc/north/installed", "var/lib/dpkg/status",
)


def check_tree(tree):
    """イメージ内にだけファイルを追加する。元ツリーのリンクを通して書き込まない。"""
    if tree == Path("/") or not tree.is_dir():
        raise ValueError("Expected an offline North Linux rootfs directory")
    for line in Path("/proc/self/mountinfo").read_text().splitlines():
        mount = Path(line.split()[4].replace(r"\040", " "))
        if tree in mount.parents:
            raise ValueError(f"Mounted filesystem inside rootfs: {mount}")
    for path in ("usr", "usr/lib", "usr/sbin", "etc", "etc/selinux", "boot", "boot/efi", "etc/fstab"):
        if (tree / path).is_symlink():
            raise ValueError(f"Unexpected symlink: /{path}")
    release_file = tree / "usr/lib/os-release"
    if release_file.is_symlink():
        raise ValueError("Unexpected /usr/lib/os-release symlink")
    release = release_file.read_text().splitlines()
    if not any(line in ('ID=north-linux', 'ID="north-linux"') for line in release):
        raise ValueError("Expected North Linux in /usr/lib/os-release")
    # Ubuntu の merged /usr と絶対リンクをホストの /sbin で解決しない。
    sbin = tree / "sbin"
    if sbin.is_symlink():
        if os.readlink(sbin) not in ("usr/sbin", "/usr/sbin"):
            raise ValueError("Unexpected /sbin target")
        sbin = tree / "usr/sbin"
    init = sbin / "init"
    if not init.is_symlink() or os.readlink(init) not in (
            "../lib/systemd/systemd", "/usr/lib/systemd/systemd", "/lib/systemd/systemd"):
        raise ValueError("Expected North Linux's systemd /sbin/init")
    for path in system_files:
        entry = tree / path
        if not entry.resolve().is_relative_to(tree) or not entry.is_file() or not entry.stat().st_size:
            raise ValueError(f"Incomplete North Linux installation: /{path}")
    for path in [tree / "etc/selinux/kobox", *(sbin / f"{n}.elf" for n in ("root", "termd", "sessiond"))]:
        if os.path.lexists(path):
            raise ValueError(f"PachaOS destination already exists: {path}")
    return "/" + str(sbin.relative_to(tree))


def root_plan(build, virtio_input):
    path = here / "root.toml"
    if not virtio_input:
        return build.parse(path)
    from compile import parse_config
    config = tomllib.loads(path.read_text())
    services = config["service"]
    services["inputd"] = {
        "image": str(build.out / "inputd.elf"),
        "virtio_input": True,
        "provides": [{"name": "events", "fd": 5, "rights": ["RECV", "WAIT"], "capacity": 8}],
    }
    services["sessiond"]["uses"].append({
        "from": "inputd.events", "fd": 17, "rights": ["CALL", "TRANSFER", "INSPECT"],
    })
    return parse_config(path, config)


def native(work, build, build_storage, adapter, *, virtio_input=False):
    sys.path.insert(0, str(userland / "personality/linux"))
    import build_lpr
    with build.lock():
        build.prepare()
        build_storage.link(build.out / "filed.elf", filed=True)
        build_storage.link(work / "storage_boot.elf")
        build_lpr.link(build, build.out / "lpr.elf")
        session = runpy.run_path(str(userland / "sessiond/build.py"))
        profiles = session["parse"](here / "session.toml")
        if virtio_input:
            profiles["north"]["input"] = True
            driver = userland / "inputd"
            build.link(driver / "native/service.c", build.out / "inputd.elf",
                       [driver / "native/virtio.c"], includes=[driver / "include", driver / "native"])
        session["link"](profiles, work / "sessiond.elf")
        # root が FileD から termd と sessiond を開く既存のサービス構成を使う。
        sys.path.insert(0, str(userland / "netd"))
        import build_netd
        build_netd.link(build.out / "netd.elf")
        subprocess.run(["bash", adapter / "build-sandbox.sh", work / "net-sandbox.elf", "--net"],
                       env=dict(os.environ, PACHA_SDK=str(build.sdk)), check=True)
        gpu = userland / "gpud/native"
        runpy.run_path(str(gpu / "build_gpud.py"))["link"](build)
        inputs = Path(os.environ.get("KOBOX_GPU_BUILD", artifacts / "gpud-virgl")).resolve()
        runpy.run_path(str(gpu / "package.py"))["package"](
            work / "gpu", inputs / "gpud-production-runtime", inputs / "gpud-production-modules")
        subprocess.run(["bash", adapter / "build-sandbox.sh", work / "gpu-sandbox.elf",
                        "--lazy-arena=gpu"], check=True)
        build.build(root_plan(build, virtio_input), work / "root.elf")
        core = os.getenv("KOBOX_PTY_CORE", artifacts / "termd-native/core.so")
        subprocess.run(["bash", adapter / "build-sandbox.sh", work / "termd.elf", "--pty"],
                       env=dict(os.environ, PACHA_SDK=str(build.sdk), KOBOX_PTY_CORE=str(core)), check=True)
        subprocess.run(["bash", adapter / "build-sandbox.sh", work / "storage.elf",
                        "--storage", "--lazy-arena"], check=True)


def root_partition(work, tree, sbin, size, fsid, esp):
    # mkfs はユーザー・グループ、ハードリンク、xattr を元のツリーから取り込む。
    # 大きな rootfs を Python のメモリやディレクトリに丸ごと複製しない。
    partition = work / "root.ext4"
    with partition.open("xb") as out:
        out.truncate(size * MiB)
    subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096", "-U", str(fsid), "-e", "remount-ro",
                    "-d", tree, partition], check=True)
    policy = runpy.run_path(str(userland / "filed/policy/install.py"))
    commands = []
    verify = {f"/{path}": tree / path for path in system_files}
    # / は BootFS が選択し、ストレージサービスが起動時にマウント済み。
    # 生デバイスのない North 側で再マウントせず、エラー時の動作は ext4 に記録する。
    # 利用者が設定済みの fstab は置き換えない。
    fstab = tree / "etc/fstab"
    if not fstab.exists() or fstab.read_text().strip() == "# UNCONFIGURED FSTAB FOR BASE SYSTEM":
        fatid = subprocess.check_output(["blkid", "-p", "-o", "value", "-s", "UUID", esp], text=True).strip()
        if not re.fullmatch("[0-9A-F]{4}-[0-9A-F]{4}", fatid):
            raise ValueError("Invalid ESP UUID")
        (work / "fstab").write_text(f"# PachaOS mounts / (ext4 UUID={fsid}) before systemd starts.\n"
                                    f"UUID={fatid} /boot/efi vfat umask=0077 0 2\n")
        if fstab.exists():
            commands.append("rm /etc/fstab")
        commands.append("write fstab /etc/fstab")
        verify["/etc/fstab"] = work / "fstab"
    else:
        verify["/etc/fstab"] = fstab
    # ESP は fstab の初期化の有無にかかわらず BootFS が指定する。
    if not (tree / "boot").exists():
        commands.append("mkdir /boot")
    if not (tree / "boot/efi").exists():
        commands.extend(["mkdir /boot/efi", "set_inode_field /boot/efi mode 040700"])
    if not (tree / "etc/selinux").exists():
        commands.append("mkdir /etc/selinux")
    commands.append("mkdir /etc/selinux/kobox")
    for name in ("root.elf", "sessiond.elf", "termd.elf"):
        verify[f"{sbin}/{name}"] = work / name
        commands.append(f"write {name} {sbin}/{name}")
        commands.append(f"set_inode_field {sbin}/{name} mode 0100755")
    for name in ("boot-efi.mount", "pacha-esp-check.service",
                 "zramswap.service.d/50-pacha.conf", "e2scrub_reap.service.d/50-pacha.conf"):
        dest = Path("etc/systemd/system") / name
        if (tree / dest.parent).is_symlink() or os.path.lexists(tree / dest):
            raise ValueError(f"North Linux already has a local override for {name}")
        if not (tree / dest.parent).exists():
            commands.append(f"mkdir /{dest.parent}")
        (work / name).parent.mkdir(exist_ok=True)
        shutil.copyfile(here / name, work / name)
        verify[f"/{dest}"] = here / name
        commands.append(f"write {name} /{dest}")
        commands.append(f"set_inode_field /{dest} mode 0100644")
    for name in ("policy", "enforce"):
        verify[f"/etc/selinux/kobox/{name}"] = work / "etc/selinux/kobox" / name
        commands.append(f"write etc/selinux/kobox/{name} /etc/selinux/kobox/{name}")
    commands.extend(policy["label_commands"]())
    for i, path in enumerate(verify):
        commands.append(f"dump {path} verify-{i}")
    # debugfs は個別のコマンド失敗を終了コードに反映しない。
    result = subprocess.run(["debugfs", "-w", "-f", "-", partition], cwd=work,
                            input="\n".join(commands) + "\n", capture_output=True, text=True, check=True,
                            env=dict(os.environ, LC_ALL="C"))
    if any(not line.startswith("debugfs ") for line in result.stderr.splitlines()):
        raise RuntimeError(result.stderr)
    for i, (path, source) in enumerate(verify.items()):
        if not filecmp.cmp(source, work / f"verify-{i}", shallow=False):
            raise RuntimeError(f"North Linux disk content mismatch: {path}")
    subprocess.run(["e2fsck", "-fn", partition], check=True)
    return partition


def boot_partition(work, package, part, fsid, disk, run, esp_part):
    prefix = "/srv/kobox2/storage"
    files = [f"{prefix}/sandbox.elf={work}/storage.elf"]
    disk.boot_files(work, files, part, fsid)
    (work / "esp-check-partuuid").write_bytes(esp_part.bytes_le)
    files.append(f"/etc/pacha/esp-check-partuuid={work}/esp-check-partuuid")
    for path in (package / "core.so", package / "manifest.bin", *sorted((package / "modules").glob("*.ko"))):
        files.append(f"{prefix}/{path.relative_to(package)}={path}")
    # NetD と FileD は同じポリシーでセッションの要求を検査する。
    runpy.run_path(str(userland / "filed/policy/install.py"))["install"](work, rules=[here / "esp.cil"])
    network = Path(os.environ.get("KOBOX_NETWORK_PACKAGE", artifacts / "kobox2-network-production")).resolve()
    prefix = "/srv/kobox2/network"
    files.append(f"{prefix}/policy={work}/etc/selinux/kobox/policy")
    files.append(f"{prefix}/sandbox.elf={work}/net-sandbox.elf")
    for path in (network / "core.so", network / "manifest.bin", *sorted((network / "modules").glob("*.ko"))):
        files.append(f"{prefix}/{path.relative_to(network)}={path}")
    gpu = work / "gpu"
    prefix = "/srv/kobox2/gpu"
    files.append(f"{prefix}/sandbox.elf={work}/gpu-sandbox.elf")
    for path in (gpu / "core.so", gpu / "manifest.bin", *sorted((gpu / "modules").glob("*.ko"))):
        files.append(f"{prefix}/{path.relative_to(gpu)}={path}")
    manifest = work / "storage.manifest"
    manifest.write_text("\n".join(files) + "\n")
    module = work / "storage.bootfs"
    subprocess.run(["go", "run", "./cmd/bootfs-image", "-manifest", manifest, "-output", module],
                   cwd=repo / "pack", check=True)
    image, _ = run.build(False, smoke=False, initial_elf=work / "storage_boot.elf",
                         supervisor=True, module=module, storage=True)
    return image


def assemble(image, esp, root, part, esp_part):
    # ESP と rootfs を同じ NVMe に置く。末尾の GPT の領域は書き込まない。
    esp_mib = (esp.stat().st_size + MiB - 1) // MiB
    root_mib, remainder = divmod(root.stat().st_size, MiB)
    if remainder or not root_mib or not esp_mib:
        raise ValueError("Invalid partition size")
    with image.open("xb") as dest:
        dest.truncate((esp_mib + root_mib + 2) * MiB)
    subprocess.run(["sgdisk", "-n", f"1:2048:+{esp_mib}M", "-t", "1:ef00", "-u", f"1:{esp_part}",
                    "-n", f"2:{(esp_mib + 1) * 2048}:+{root_mib}M", "-t", "2:8300",
                    "-u", f"2:{part}", image], check=True)
    for source, start in ((esp, 1), (root, esp_mib + 1)):
        subprocess.run(["dd", f"if={source}", f"of={image}", "bs=1M", f"seek={start}",
                        "conv=notrunc,sparse", "status=none"], check=True)


def plain_log(log):
    # systemd colors the unit name separately and uses an ellipsis for long descriptions.
    plain = re.sub(rb"\x1b\[[0-9;:]*[mK]", b"", log)
    return re.sub(rb"\[\d+\.\d+\] Thread \d+ exited result=-?\d+\r*\n", b"", plain)


def unit_status(log, action, name):
    pattern = rb"\[\s*OK\s*\]\s+" + re.escape(action + b" " + name) + rb"(?=\s|\.|\xe2\x80\xa6|$)"
    return re.search(pattern, plain_log(log)) is not None


def reached_target(log, name):
    return unit_status(log, b"Reached target", name)


def started_network(log):
    return all(unit_status(log, b"Started", unit) for unit in
               (b"systemd-resolved.service", b"NetworkManager.service"))


def checked_esp(log):
    # 事前マウントや検査失敗のまま systemd が起動しても合格にしない。
    markers = (b" ready for userspace check", b"lpr_supervisor: north PID 1 ready",
               b" opened for checking", b" check closed, accepted=1", b" on /boot/efi (vfat)")
    positions = [log.find(marker) for marker in markers]
    return positions[0] >= 0 and positions == sorted(positions) and b"check closed, accepted=0" not in log


def check_cpus(log, expected):
    # ストレージなどのサンドボックスが起動する CPU 数とは区別する。
    online = re.search(rb"\bSMP: (\d+) CPUs? online\b", log)
    if not online or int(online[1]) != expected:
        actual = int(online[1]) if online else "unknown"
        raise RuntimeError(f"Expected {expected} PachaOS CPUs online, got {actual}")


def save_screen(monitor, output):
    # 初回設定の表示待ちと Xorg の起動失敗を、同じ起動の画面で区別する。
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(5)
        client.connect(str(monitor))
        with client.makefile("rb") as replies:
            if "QMP" not in json.loads(replies.readline()):
                raise ValueError("Missing QMP greeting")
            for command in ({"execute": "qmp_capabilities"},
                            {"execute": "screendump", "arguments": {
                                "filename": str(output.resolve()), "format": "png"}}):
                client.sendall(json.dumps(command).encode() + b"\n")
                while True:
                    reply = json.loads(replies.readline())
                    if "event" not in reply:
                        break
                if "return" not in reply:
                    raise ValueError(f"QMP capture failed: {reply}")


def boot(image, work, disk, run, fsid, cpus=2, *, virtio_input=False):
    variables = work / "vars.fd"
    shutil.copyfile(run.ovmf / "OVMF_VARS_4M.fd", variables)
    log = image.with_suffix(".serial.log")
    kvm = os.access("/dev/kvm", os.R_OK | os.W_OK)
    machine = "q35,accel=kvm,kernel-irqchip=split" if kvm else "q35,accel=tcg"
    storage = disk.arguments(image)
    storage[1] += ",aw-bits=48"
    args = [run.qemu, "-machine", machine, "-cpu", "host" if kvm else "max", "-m", "4096",
            "-smp", str(cpus), "-display", "none", "-no-reboot", "-monitor", "none",
            # 仮想 NIC は QEMU 内の DHCP を利用し、ホストや外部には転送しない。
            "-netdev", "user,id=isolated,restrict=on", "-device",
            "virtio-net-pci,disable-legacy=on,iommu_platform=on,netdev=isolated,addr=05.0",
            "-drive", f"if=pflash,format=raw,readonly=on,file={run.ovmf}/OVMF_CODE_4M.fd",
            "-drive", f"if=pflash,format=raw,file={variables}",
            "-serial", "stdio", "-chardev", "null,id=keys", "-device", "pci-serial,chardev=keys",
            *storage, "-vga", "none", "-device",
            "virtio-gpu-pci,disable-legacy=on,iommu_platform=on,ioeventfd=on"]
    if virtio_input:
        args.extend(["-device", "virtio-keyboard-pci,disable-legacy=on,iommu_platform=on,addr=06.0",
                     "-device", "virtio-mouse-pci,disable-legacy=on,iommu_platform=on,addr=07.0"])
    # 制御ソケットは一時ディレクトリ内でのみ公開する。
    with tempfile.TemporaryDirectory(dir="/tmp") as temp, log.open("xb") as serial:
        monitor = Path(temp) / "qmp"
        args.extend(["-qmp", f"unix:{monitor},server=on,wait=off"])
        vm = subprocess.Popen(args, stdout=serial)
        try:
            deadline = time.monotonic() + (360 if kvm else 600)
            handoff = reached = None
            while time.monotonic() < deadline:
                data = log.read_bytes()
                if b"You are in emergency mode" in data or reached_target(data, b"emergency.target"):
                    raise RuntimeError(f"North Linux entered emergency mode. See {log}")
                if b"Freezing execution." in data:
                    raise RuntimeError(f"systemd froze during initialization. See {log}")
                if b"Failed to start north-firstboot." in plain_log(data):
                    raise RuntimeError(f"North Linux initial setup failed. See {log}")
                if vm.poll() is not None or any(m in data for m in (
                        b"PANIC", b"User fault", b"User tasks finished", b"Desktop launch failed",
                        b"north workload exited", b"north session 1 terminated", b"lpr: load ",
                        b"lpr_supervisor: north failed", b"Initial ELF launch failed")):
                    break
                # LPR は Linux ELF とインタプリタをロードした後で ready を送る。
                # これは systemd の各 unit の起動完了を意味しない。
                if handoff is None and checked_esp(data) and unit_status(
                        data, b"Mounted", b"boot-efi.mount") and all(m in data for m in (
                        b"Welcome to the PachaOS Microkernel!",
                        f"mounted filesystem {fsid}".encode(),
                        b"[storage_boot] loaded /sbin/root.elf", b"root: filed ready",
                        b"root: termd ready", b"root: netd ready", b"root: gpud ready", b"root: sessiond ready", b"lpr_supervisor: north PID 1 ready")):
                    check_cpus(data, cpus)
                    if virtio_input and b"root: inputd ready" not in data:
                        raise RuntimeError(f"North started without VirtIO input. See {log}")
                    handoff = time.monotonic()
                if handoff is not None and reached is None and started_network(data) and all(
                        reached_target(data, unit) for unit in
                        (b"local-fs.target", b"boot-complete.target", b"multi-user.target", b"graphical.target")):
                    reached = time.monotonic()
                # デバイスの既定の待機時間 (90 秒) を過ぎても通常起動を維持すること。
                if reached is not None and time.monotonic() >= max(reached + 5, handoff + 105):
                    return
                time.sleep(0.1)
            else:
                if b"north-firstboot.service" in data:
                    try:
                        save_screen(monitor, image.with_suffix(".firstboot.png"))
                    except (OSError, ValueError) as exc:
                        print(f"Could not capture the North Linux screen: {exc}", file=sys.stderr)
        finally:
            vm.terminate()
            try:
                vm.wait(timeout=5)
            except subprocess.TimeoutExpired:
                vm.kill()
                vm.wait()
    raise RuntimeError(f"North Linux boot failed or timed out. See {log}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rootfs", type=Path, help="North Linux の build/desktop.py --installed 適用済み root")
    parser.add_argument("output", type=Path, help="新しいイメージを置く未作成のディレクトリ")
    parser.add_argument("--root-mib", type=int, default=16384)
    parser.add_argument("--cpus", type=int, default=2, help="通常起動の検証に使う QEMU の vCPU 数")
    parser.add_argument("--virtio-input", action="store_true",
                        help="North セッションで VirtIO キーボードとマウスを使う")
    parser.add_argument("--scratch", type=Path, help="一時 ext4 とビルドに使うディレクトリ")
    options = parser.parse_args()
    tree = options.rootfs.resolve(strict=True)
    output = options.output.resolve()
    scratch = options.scratch.resolve(strict=True) if options.scratch else output
    if any(path.is_relative_to(tree) for path in (output, scratch, repo)):
        parser.error("The output and project must be outside the rootfs")
    if options.root_mib <= 0:
        parser.error("--root-mib must be positive")
    if options.cpus <= 0:
        parser.error("--cpus must be positive")
    if "," in str(output) or "," in str(scratch):
        parser.error("QEMU image paths cannot contain a comma")
    sbin = check_tree(tree)
    package = Path(os.environ.get("KOBOX_STORAGE_PACKAGE", artifacts / "north-efi-storage/pci-package")).resolve()
    if not (package / "manifest.bin").is_file():
        parser.error("Set KOBOX_STORAGE_PACKAGE to the PCI storage package directory")
    os.environ["PATH"] += os.pathsep + "/usr/sbin"
    # VirtIO 入力時の keys は null。対話試験で実際の UART を使うイメージは
    # PACHA_BOOT_PCI_SERIAL=1 を指定すれば従来の受信処理を組み込める。
    os.environ.setdefault("PACHA_BOOT_PCI_SERIAL", "null" if options.virtio_input else "1")
    os.environ["PACHA_BOOT_GPU"] = "1"
    os.environ["PACHA_BOOT_INPUT"] = "1" if options.virtio_input else "0"
    os.environ["PACHA_BOOT_NETWORK"] = "1"
    output.mkdir(mode=0o700, parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
        work = Path(tmp)
        os.environ["CAPOS_TEST_OUT"] = str(work / "boot")
        sys.path.insert(0, str(userland / "kobox2_adapter/tests"))
        from launch import build, build_storage, adapter, disk, run
        native(work, build, build_storage, adapter, virtio_input=options.virtio_input)
        part, fsid, esp_part = uuid.uuid4(), uuid.uuid4(), uuid.uuid4()
        esp = boot_partition(work, package, part, fsid, disk, run, esp_part)
        root = root_partition(work, tree, sbin, options.root_mib, fsid, esp)
        image = output / "north.img"
        assemble(image, esp, root, part, esp_part)
        root.unlink()
        print(f"Booting {image} with {options.cpus} vCPUs and root UUID {fsid}")
        boot(image, work, disk, run, fsid, cpus=options.cpus, virtio_input=options.virtio_input)
        print(f"North Linux reached graphical.target with NetworkManager and systemd-resolved on {image}")


if __name__ == "__main__":
    main()
