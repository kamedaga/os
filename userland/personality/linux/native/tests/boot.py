"""一時GPT上の動的リンク版BusyBoxを二つのWorkloadで実行する。"""
import os
from pathlib import Path
import runpy
import re
from unittest.mock import patch
import shutil
import subprocess
import sys

tests = Path(__file__).resolve().parent
userland = tests.parents[3]
sys.path.insert(0, str(userland / "kobox2_adapter/tests"))
from launch import build, build_storage, disk, run, adapter, pci
sys.path.insert(0, str(tests.parent))
import build_lpr
from transfer import check_exit


def verify(log, cpus):
    online = "0" if cpus == 1 else f"0-{cpus - 1}"
    for uid in (0, 1000):
        marker = f"Linux virtual files passed uid={uid} online={online}"
        if marker + "\n" not in log.replace("\r", ""):
            raise RuntimeError(f"Missing {marker}")
    for marker in ("NATIVE_FS_DEVICE_LIFECYCLE=PASS", ": mounted filesystem ", ": unmounting filesystem "):
        if log.count(marker) != 1:
            raise RuntimeError(f"Expected a single storage lifecycle: {marker}")
    if log.index(": unmounting filesystem ") < log.index("root: filed stopping"):
        raise RuntimeError("Storage stopped before FileD")
    released = re.search(r"Module: (\d+) bytes, reclaimed (\d+) pages", log)
    if not released:
        raise RuntimeError("Missing storage module")
    check_exit(log.replace("[storage] check access for rdinit=/init failed: -2, ignoring", ""),
               reclaimed=int(released[2]))
    for marker in ("alpha:pid=1", "beta:pid=1", "Linux privilege drop passed",
                   "root: stopped, all service FDs released"):
        if marker not in log:
            raise RuntimeError(f"Missing {marker}")
    for marker in ("PID 1 ready", "workload exited (0)", "Direct Queue reply received",
                   "Linux process and descriptor semantics passed", "Linux fork TLS signal futex mmap passed",
                   "Linux threads memory credentials passed", "Linux virtual files passed", "Linux UNIX sockets and SCM_RIGHTS passed", "Linux compatibility operations passed", "status=0"):
        if log.count(marker) != 2:
            raise RuntimeError(f"Expected two instances of {marker}")
    if "User fault" in log or "lpr: exception" in log:
        raise RuntimeError("Unexpected session failure")


def fixture(tree, alpine):
    for name in ("bin", "lib", "proc", "dev", "sys"):
        (tree / name).mkdir(parents=True, exist_ok=True)
    (tree / "dev/provider").write_bytes(b"published")
    (tree / "dev/zero").write_bytes(b"shadowed")
    shutil.copy(alpine / "bin/busybox", tree / "bin/sh")
    shutil.copy(alpine / "lib/ld-musl-x86_64.so.1", tree / "lib")
    subprocess.run(["musl-gcc", "-fPIC", "-shared", "-o", tree / "lib/libprobe.so",
                    tests / "library.c"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/check", tests / "check.c",
                    "-L", tree / "lib", "-lprobe"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/semantics", tests / "semantics.c"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-pthread", "-o", tree / "bin/runtime", tests / "runtime.c"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/pseudofs", tests / "pseudofs.c"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/unix", tests / "unix.c"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/compat", tests / "compat.c"], check=True)
    (tree / "data").write_bytes(b"PachaOS" + bytes(4089))
    (tree / "data").chmod(0o644)
    (tree / "scratch").mkdir(exist_ok=True)
    (tree / "scratch").chmod(0o777)


def prepare(interactive=False):
    if not pci or not Path(pci).is_dir():
        raise SystemExit("Set KOBOX_STORAGE_PACKAGE to the PCI storage package directory")
    if not os.environ.get("LPR_ALPINE"):
        raise SystemExit("Set LPR_ALPINE to an Alpine rootfs directory")
    alpine = Path(os.environ["LPR_ALPINE"])
    base = build.out / ("linux-console" if interactive else "linux-boot")
    module = base / "storage.bootfs"
    manifest = base / "storage.manifest"
    sandbox = build.out / "storage-sandbox.elf"
    elf = build.out / "launch.elf"
    root = build.out / "linux-root.elf"
    with build.lock():
        build.prepare()
        subprocess.run(["bash", adapter / "build-sandbox.sh", sandbox, "--storage", "--lazy-arena"],
                       check=True, cwd=build.repo)
        build_storage.link(build.out / "filed.elf", filed=True)
        build_storage.link(elf, None)
        if interactive:
            build_lpr.link(build, build.out / "lpr.elf")
        else:
            with patch.dict(os.environ, PACHAOS_MUSL_EXTRA_LINK_FLAGS="-Wl,--wrap=file_direct_call"):
                build_lpr.link(build, build.out / "lpr-test.elf", [tests / "queue.c"])
        if interactive:
            core = os.environ.get("KOBOX_PTY_CORE", build.repo / ".artifacts/termd-native/core.so")
            if not Path(core).is_file():
                raise SystemExit("Build the kobox2 console core with bash tools/build_termd_vt.sh --pty")
            subprocess.run(["bash", adapter / "build-sandbox.sh", build.out / "termd.elf", "--pty"],
                           env=dict(os.environ, PACHA_SDK=str(build.sdk), KOBOX_PTY_CORE=str(core)), check=True)
        builder = runpy.run_path(str(userland / "sessiond/build.py"))
        dual = interactive and os.getenv("PACHA_DUAL_TEST") == "1"
        catalog = "dual-sessions.toml" if dual else "console.toml"
        profiles = builder["parse"](tests / (catalog if interactive else "profiles.toml"))
        builder["link"](profiles, build.out / "linux-sessions.elf")
        desktop = "dual.toml" if dual else "interactive.toml"
        plan = build.parse(tests / (desktop if interactive else "boot.toml"))
        build.build(plan, root)
        fixture(base / "fixture", alpine)
        if interactive:
            subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", base / "fixture/bin/jobprobe",
                            tests / "jobprobe.c"], check=True)
            subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", base / "fixture/bin/mounts",
                            tests / "mounts.c"], check=True)
            (base / "fixture/sbin").mkdir(exist_ok=True)
            shutil.copy(build.out / "termd.elf", base / "fixture/sbin/termd.elf")
            subprocess.run(["bash", userland / "capsule/build.sh", base / "fixture/bin/capsule"], check=True)
            shutil.copy(userland / "capsule/dev.yaml", base / "fixture/dev.yaml")
            examples = userland / "capsule/tests"
            for name in ("producer", "consumer"):
                build.link(examples / f"{name}.c", base / f"fixture/sbin/{name}.elf")
            shutil.copy(examples / "services.yaml", base / "fixture/services.yaml")
            shutil.copy(examples / "overlay.yaml", base / "fixture/overlay.yaml")
            shutil.copy(userland / "capsule/workspace.yaml", base / "fixture/workspace.yaml")
            shutil.copy(build.out / "linux-sessions.elf", base / "fixture/sbin/sessiond.elf")
            (base / "fixture/hello").write_text("Hello from PachaOS!\n")
            for name in ("busybox", "ps", "readlink", "wc", "grep", "mkfifo", "stty", "tty", "sleep", "ls", "cat", "uname", "pwd", "env", "id", "echo", "true", "false"):
                shutil.copy(alpine / "bin/busybox", base / "fixture/bin" / name)
        prefix = "/srv/kobox2/storage"
        files = [f"{prefix}/sandbox.elf={sandbox}"]
        args = disk.prepare(base, root, files)
        pkg = Path(pci).resolve()
        files += [f"{prefix}/{f.relative_to(pkg)}={f}" for f in sorted(pkg.rglob("*")) if f.is_file()]
        manifest.write_text("\n".join(files) + "\n")
        subprocess.run(["go", "run", "./cmd/bootfs-image", "-manifest", manifest, "-output", module],
                       cwd=build.repo / "pack", check=True)
    with patch.dict(os.environ, PACHA_BOOT_PCI_SERIAL="1" if interactive else "0"):
        image = run.build(False, smoke=False, initial_elf=elf, supervisor=True, module=module, storage=True)
    return image, args


if __name__ == "__main__":
    image, args = prepare()
    for cpus in (1, 2, 4):
        run.boot(*image, "max", 1024, cpus=cpus, check_program=lambda log: verify(log, cpus), extra_args=args)
