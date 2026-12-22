"""ストレージ起動、FileD経由の実行とファイル操作、異常終了時の回収を検査する。"""
import subprocess
import sys
import disk
import os
import re
from pathlib import Path
from transfer import adapter, build, run, check_exit


storage = adapter.parent / "storage_boot"
sys.path.insert(0, str(storage))
import build_storage

pci = os.getenv("KOBOX_STORAGE_PACKAGE")
package = pci or os.getenv("KOBOX_RAM_PACKAGE")


def verify(log):
    released = re.search(r"Module: (\d+) bytes, reclaimed (\d+) pages", log)
    if not released or int(released[1]) != module.stat().st_size:
        raise RuntimeError("Module not loaded")
    # Linuxの通常のinit探索で出る診断だけを、試験プログラムの失敗と区別する。
    log = log.replace("[storage] check access for rdinit=/init failed: -2, ignoring", "")
    check_exit(log, reclaimed=int(released[2]))
    expected = "Kobox2 storage online" if package else "Kobox2 rejection passed"
    if pci:
        expected = "[storage_boot] root ready"
        if log.count("NATIVE_FS_DEVICE_LIFECYCLE=PASS") != 1:
            raise RuntimeError("Expected a single storage lifecycle through FileD shutdown")
        for marker in (
            "root: filed ready", "root: logd ready", "native: Hello, token=", "root: native ready",
            "probe: native FileD I/O passed", "receiver: FileD transfer passed",
            "probe: FileD direct queue passed", "probe: FileD shared mapping passed",
            "probe: FileD private mapping passed", "probe: FileD session passed",
            "probe: FileD client isolation passed", "probe: 40 concurrent files passed",
            "root: probe ready", "filed: rootfs unmounted", "root: stopped, all service FDs released",
        ):
            if marker not in log:
                raise RuntimeError(f"Missing {marker}")
    if expected not in log or "User fault" in log:
        raise RuntimeError("Unexpected sandbox exit")


if __name__ == "__main__":
    elf = build.out / "launch.elf"
    sandbox = build.out / "storage-sandbox.elf"
    with build.lock():
        build.prepare()
        subprocess.run(["bash", adapter / "build-sandbox.sh", sandbox, "--storage", "--lazy-arena"],
                       check=True, cwd=build.repo)
        module = Path(os.environ.get("CAPOS_TEST_OUT", build.out)) / "storage.bootfs"
        module.parent.mkdir(parents=True, exist_ok=True)
        manifest = module.with_suffix(".manifest")
        prefix = "/srv/kobox2/storage" if pci else "/srv/kobox2/ramfs"
        files = [f"{prefix}/sandbox.elf={sandbox}"]
        args = []
        if pci:
            root = build.out / "disk-root.elf"
            build_storage.link(build.out / "filed.elf", filed=True)
            bindir = module.parent / "fixture/sbin"
            bindir.mkdir(parents=True, exist_ok=True)
            for name in ("receiver", "probe", "native"):
                target = bindir / f"{name}.elf"
                build.link(storage / f"tests/{name}.c", target, files=True)
                target.chmod(0o755)
            build.build(build.parse(storage / "tests/boot.toml"), root)
            args = disk.prepare(module.parent, root, files)
        if package:
            base = Path(package).resolve()
            files += [f"{prefix}/{f.relative_to(base)}={f}" for f in sorted(base.rglob("*")) if f.is_file()]
        manifest.write_text("\n".join(files) + "\n")
        subprocess.run(["go", "run", "./cmd/bootfs-image", "-manifest", manifest, "-output", module],
                       cwd=build.repo / "pack", check=True)
        build_storage.link(elf, None if pci else adapter / "tests/launch.c")
    image = run.build(False, smoke=False, initial_elf=elf, supervisor=True, module=module, storage=bool(pci))
    for cpus in (1, 2, 4):
        run.boot(*image, "max", 1024, cpus=cpus, check_program=verify, extra_args=args)
