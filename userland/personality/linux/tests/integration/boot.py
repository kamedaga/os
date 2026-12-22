"""一時 GPT 上で二つの BusyBox シェルと権限を限定したプロセスを試験する。"""
import os
from pathlib import Path
import runpy
import re
from unittest.mock import patch
import shutil
import subprocess
import struct
import tempfile
import sys

tests = Path(__file__).resolve().parent
userland = tests.parents[3]
sys.path.insert(0, str(userland / "kobox2_adapter/tests"))
from launch import build, build_storage, disk, run, adapter, pci
sys.path.insert(0, str(tests.parents[1]))
import build_lpr
from transfer import check_exit


def check_selinux(log, permissive):
    mode = int(not permissive)
    if f"SELinux: storage policy loaded, enforcing={mode}" not in log:
        raise RuntimeError("Missing SELinux storage policy")
    for marker in ("SELinux query port passed", "SELinux namespace delegation passed",
                   "SELinux domain transitions passed", "SELinux management passed", "Linux selinuxfs passed",
                   "SELinux writer passed", "SELinux reader passed", "SELinux FD checks passed"):
        if marker not in log:
            raise RuntimeError(f"Missing {marker}")
    denials = [line for line in log.splitlines()
               if "avc:  denied" in line and f"permissive={int(permissive)}" in line]
    expected = [
        ("reader_t", "workload_t", "fd", "use"),
        ("reader_t", "private_t", "file", "read"),
        ("inspector_t", "private_t", "file", "read"),
    ]
    if not permissive:
        expected.append(("workload_t", "policy_t", "file", "write"))
    for source, target, kind, permission in expected:
        role = "system_r" if kind == "fd" else "object_r"
        tokens = (f"scontext=system_u:system_r:{source} ", f"tcontext=system_u:{role}:{target} ",
                  f"tclass={kind} ", f"{{ {permission} ")
        if not any(all(token in line for token in tokens) for line in denials):
            raise RuntimeError(f"Missing AVC for {source} -> {target} {kind}:{permission}")


def verify(log, cpus, *, permissive=False):
    check_selinux(log, permissive)
    online = "0" if cpus == 1 else f"0-{cpus - 1}"
    for uid in (0, 1000):
        if f"Linux credentials passed uid={uid}\n" not in log.replace("\r", ""):
            raise RuntimeError(f"Missing credentials result for uid={uid}")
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
    # 壊れたポリシーを意図的に 1 回だけ渡し、元の世代の維持を検査する。
    invalid = "[storage] SELinux: failed to load policy"
    if log.count(invalid) != 1:
        raise RuntimeError("Expected one rejected policy reload")
    log = log.replace(invalid, "")
    check_exit(log.replace("[storage] check access for rdinit=/init failed: -2, ignoring", ""),
               reclaimed=int(released[2]))
    for marker in ("Linux extended attributes passed", "Linux inherited descriptors passed",
                   "Linux worker exec passed", "Linux worker privilege drop passed",
                   "Linux clone and image loading passed",
                   "Linux privileged exec passed", "alpha:pid=1", "beta:pid=1", "Linux privilege drop passed",
                   "Linux limited capability profile passed", "root: stopped, all service FDs released"):
        if marker not in log:
            raise RuntimeError(f"Missing {marker}")
    for uid in (0, 1000, 1201):
        marker = f"Direct Queue reply received pid=1 uid={uid}"
        if marker not in log:
            raise RuntimeError(f"Missing {marker}")

    for marker in ("PID 1 ready", "workload exited (0)"):
        if log.count(marker) != 4:
            raise RuntimeError(f"Expected four instances of {marker}")
    for marker in ("Linux process and descriptor semantics passed", "Linux fork TLS signal futex mmap passed",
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
    for name in ("runtime", "credentials"):
        subprocess.run(["musl-gcc", "-fPIE", "-pie", "-pthread", "-o", tree / "bin" / name,
                        tests / f"{name}.c"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/pseudofs", tests / "pseudofs.c"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/unix", tests / "unix.c"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/compat", tests / "compat.c"], check=True)
    (tree / "data").write_bytes(b"PachaOS" + bytes(4089))
    (tree / "data").chmod(0o644)
    (tree / "scratch").mkdir(exist_ok=True)
    (tree / "scratch").chmod(0o777)


def privilege_fixture(tree):
    policy = userland / "filed/policy/build.sh"
    updated = subprocess.check_output(["bash", policy, tests / "labels.cil", tests / "reload.cil"])
    (tree / "updated.policy").write_bytes(updated)
    (tree / "labelled").write_bytes(b"P")
    (tree / "labelled").chmod(0o644)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/labels",
                    tests / "labels.c"], check=True)
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", tree / "bin/domains",
                    tests / "domains.c"], check=True)
    shutil.copy(tree / "bin/domains", tree / "bin/entry")
    shutil.copy(tree / "bin/domains", tree / "bin/denied-entry")
    script = tree / "bin/domain-script"
    script.write_text("#!/bin/domains script\n")
    script.chmod(0o755)
    binary = tree / "bin/privilege"
    subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", binary, tests / "privilege.c"],
                   check=True)

    for name in ("setid", "filecap"):
        shutil.copy(binary, tree / "bin" / name)

    script = tree / "bin/script"
    script.write_text("#!/bin/privilege script mode\n")
    script.chmod(0o755)
    link = tree / "bin/sh-link"
    link.unlink(missing_ok=True)
    link.symlink_to("sh")
    subprocess.run(["musl-gcc", "-no-pie", "-o", tree / "bin/fixed",
                    tests / "fixed.c"], check=True)
    (tree / "secret").write_bytes(b"X")


def install_privileges(image, *, console=False):
    # ホストの実行ファイルに特権を与えず、試験用 ext4 の inode だけを変更する。
    with tempfile.TemporaryDirectory() as directory:
        caps = Path(directory) / "capability"
        caps.write_bytes(struct.pack("<5I", 0x02000001, 1 << 5, 0, 0, 0))
        commands = [
            # DAC では書ける状態にし、policy_t だけで拒否されることを確認する。
            "set_inode_field /etc/selinux/kobox/enforce mode 0100666",
            "ea_set /bin/denied-entry security.selinux system_u:object_r:denied_entry_t",
            "ea_set /bin/domain-script security.selinux system_u:object_r:entry_t",
            "ea_set /bin/entry security.selinux system_u:object_r:entry_t",
            "ea_set /labelled security.selinux system_u:object_r:private_t",
            "set_inode_field /secret uid 0",
            "set_inode_field /secret mode 0100400",
            "set_inode_field /bin/script uid 0",
            "set_inode_field /bin/script mode 0104755",
            "set_inode_field /bin/setid uid 0",
            "set_inode_field /bin/setid gid 42",
            "set_inode_field /bin/setid mode 0106755",
            f"ea_set -f {caps} /bin/filecap security.capability",
        ]

        if console:
            commands = [
                "set_inode_field /bin/mounts uid 0",
                "set_inode_field /bin/mounts mode 0104755",
            ]

        disk.edit_ext4(image, commands)


def prepare(interactive=False, *, permissive=False, login=False):
    if not pci or not Path(pci).is_dir():
        raise SystemExit("Set KOBOX_STORAGE_PACKAGE to the PCI storage package directory")
    if not os.environ.get("LPR_ALPINE"):
        raise SystemExit("Set LPR_ALPINE to an Alpine rootfs directory")
    alpine = Path(os.environ["LPR_ALPINE"])
    base = build.out / ("linux-audit" if permissive else "linux-boot")
    if interactive:
        base = build.out / ("linux-login" if login else "linux-console")
    if login and (not interactive or os.getenv("PACHA_DUAL_TEST") == "1"):
        raise ValueError("Login requires a single interactive console")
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
        if login:
            catalog = "login.toml"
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
            subprocess.run(["musl-gcc", "-fPIE", "-pie", "-o", base / "fixture/bin/isolation",
                            tests / "isolation.c"], check=True)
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
        if login:
            import login_fixture
            login_fixture.install(base / "fixture")
        prefix = "/srv/kobox2/storage"
        files = [f"{prefix}/sandbox.elf={sandbox}"]
        if not interactive:
            privilege_fixture(base / "fixture")

        rules = [tests / ("login.cil" if login else "labels.cil")]
        marker = base / "fixture/permissive-test"
        marker.unlink(missing_ok=True)
        if permissive:
            marker.touch()
        args = disk.prepare(base, root, files, permissive=permissive, rules=rules)
        if not interactive:
            install_privileges(base / "fixture.img")
        if login:
            disk.edit_ext4(base / "fixture.img", login_fixture.ownership(base / "fixture"))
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
