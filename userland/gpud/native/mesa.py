"""Linux版歯車とAlpineのMesaをFileDのルートに配置する。"""
from pathlib import Path
import os
import runpy
import shutil
import subprocess
import sys

here = Path(__file__).resolve().parent
userland = here.parents[1]
sys.path.insert(0, str(userland / "personality/linux"))
import build_lpr


def install(build, tree, interactive):
    artifacts = build.repo / ".artifacts"
    build_lpr.link(build, build.out / "lpr.elf")
    builder = runpy.run_path(str(userland / "sessiond/build.py"))
    profiles = builder["parse"](here / "gears.toml")
    if interactive:
        profiles["gears"]["args"] = b"--loop\0"
    builder["link"](profiles, build.out / "linux-sessions.elf")
    for folder in ("bin", "lib", "tmp", "dev", "proc", "sys"):
        (tree / folder).mkdir(parents=True, exist_ok=True)
    alpine = Path(os.environ.get("LPR_ALPINE", build.out / "linux-boot/fixture"))
    loader = "ld-musl-x86_64.so.1"
    shutil.copy(alpine / "lib" / loader, tree / "lib" / loader)
    libc = tree / "lib/libc.musl-x86_64.so.1"
    if not libc.is_symlink():
        libc.symlink_to(loader)
    source = artifacts / "kobox2-amdgpu-mesa-package/rootfs"
    package = runpy.run_path(str(build.repo / "pack/scripts/build_amdgpu_mesa_package.py"))
    for path in (source / "usr").rglob("*"):
        if not path.is_file():
            continue
        dest = tree / path.relative_to(source)
        dest.parent.mkdir(parents=True, exist_ok=True)
        link = package["marker_target"](path)
        if link:
            if not dest.is_symlink():
                dest.symlink_to(link)
        else:
            shutil.copy(path, dest)
    driver = tree / "usr/lib/dri/virtio_gpu_dri.so"
    if not driver.is_symlink():
        driver.symlink_to("libdril_dri.so")
    subprocess.run(["bash", build.repo / "pack/scripts/build_amdgpu_mesa_gears.sh",
                    tree / "bin/mesa-gears"], check=True,
                   env=dict(os.environ, MESA_GEARS_DRM_DRIVER="virtio_gpu"))
