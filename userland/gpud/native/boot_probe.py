"""新ABIのrootから単一のGPU所有者を起動し、停止まで検査する。"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import time
import tempfile

here = Path(__file__).resolve().parent
userland = here.parents[1]
artifacts = userland.parent / ".artifacts"
output = "gpud-mesa-live" if "--show" in sys.argv else "gpud-mesa" if "--mesa" in sys.argv else "gpud-probe"
os.environ.setdefault("CAPOS_TEST_OUT", str(artifacts / output))
os.environ.setdefault("KOBOX_GPU_BUILD", str(artifacts / "gpud-virgl"))
sys.path.insert(0, str(userland / "kobox2_adapter/tests"))
from launch import build, build_storage, disk, run, adapter, pci
import build_gpud
from package import package


def prepare(interactive=False, mesa=False):
    base = run.out
    artifacts = build.repo / ".artifacts"
    storage = Path(pci).resolve()
    gpu = base / "gpu"
    inputs = Path(os.environ.get("KOBOX_GPU_BUILD", artifacts))
    package(gpu, inputs / "gpud-production-runtime", inputs / "gpud-production-modules")
    files = []
    with build.lock():
        build.prepare()
        for name, path, flags in (("gpu", gpu, ["--lazy-arena=gpu"]),
                                  ("storage", storage, ["--storage", "--lazy-arena"])):
            sandbox = base / f"{name}-sandbox.elf"
            subprocess.run(["bash", adapter / "build-sandbox.sh", sandbox, *flags], check=True)
            prefix = f"/srv/kobox2/{name}"
            files.append(f"{prefix}/sandbox.elf={sandbox}")
            for f in (path / "core.so", path / "manifest.bin", *sorted((path / "modules").glob("*.ko"))):
                files.append(f"{prefix}/{f.relative_to(path)}={f}")
        includes = build_gpud.link(build)
        if mesa:
            from mesa import install
            install(build, base / "fixture", interactive)
        else:
            build.link(here / "probe.c", build.out / "gpud-probe.elf", includes=includes)
            build.link(here / "probe.c", build.out / "gpud-primary.elf", includes=includes,
                       flags=["-DPRIMARY_DISPLAY"])
        build_storage.link(build.out / "filed.elf", filed=True)
        root = base / "root.elf"
        plan = build.parse(here / ("mesa.toml" if mesa else "probe.toml"))
        if mesa and not interactive:
            plan = plan._replace(stop_when_ready=False, shutdown=10000)
        if interactive:
            plan = plan._replace(shutdown=0, stop_when_ready=False)
        build.build(plan, root)
        args = disk.prepare(base, root, files, size_mib=512 if mesa else 64)
        elf = base / "gpu-probe.elf"
        build_storage.link(elf)
        manifest = base / "gpu.manifest"
        module = base / "gpu.bootfs"
        manifest.write_text("\n".join(files) + "\n")
        subprocess.run(["go", "run", "./cmd/bootfs-image", "-manifest", manifest, "-output", module],
                       cwd=build.repo / "pack", check=True)
    os.environ["PACHA_BOOT_GPU"] = "1"
    image, _ = run.build(False, smoke=False, initial_elf=elf, supervisor=True, module=module, storage=True)
    return image, args


def bios_disk(image):
    # OVMFが先にGPUを初期化しないよう、同じカーネルとBootFSをBIOSから起動する。
    limine = run.limine().parents[2]
    kernel = run.out / "out/bin/kernel.elf"
    module = run.out / "gpu.bootfs"
    size = 32 + ((kernel.stat().st_size + module.stat().st_size + 1048575) >> 20)
    with image.open("xb") as f:
        f.truncate(size << 20)
    subprocess.run(["sgdisk", "-o", "-n", "1:2048:+1M", "-t", "1:ef02",
                    "-n", "2:4096:0", "-t", "2:ef00", image], check=True)
    volume = f"{image}@@2097152"
    subprocess.run(["mformat", "-i", volume, "-T", str(size * 2048 - 4096 - 33), "::"], check=True)
    for source, dest in ((limine / "share/limine/limine-bios.sys", "limine-bios.sys"),
                         (run.out / "limine.conf", "limine.conf"),
                         (kernel, "KERNEL.ELF"), (module, "BOOT.BIN")):
        subprocess.run(["mcopy", "-i", volume, source, f"::/{dest}"], check=True)
    subprocess.run([limine / "bin/limine", "bios-install", image], check=True)


def verify(log):
    for marker in ("root: filed ready", "root: gpud ready", "root: primary_probe ready",
                   "root: render_probe ready", "NATIVE_GPUD_DEVICE_LIFECYCLE=PASS",
                   "gpud: status=0 shutdown=0", "root: stopped, all service FDs released",
                   "User tasks finished"):
        if marker not in log:
            raise RuntimeError(f"Missing {marker}")
    if log.count("GPU client: VirGL 64x64 clear verified") != 2:
        raise RuntimeError("Both clients must render to independent VirGL resources")


def boot(interactive, mesa):
    if not pci:
        raise SystemExit("Set KOBOX_STORAGE_PACKAGE to the NVMe package directory")
    _, args = prepare(interactive, mesa)
    args[1] += ",aw-bits=48"
    serial = run.out / "gpu-serial.log"
    serial.write_text("")
    with tempfile.TemporaryDirectory(dir=run.out) as work:
        image = Path(work) / "boot.img"
        bios_disk(image)
        command = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,kernel-irqchip=split",
                   "-cpu", "host", "-smp", "4", "-m", "4G", "-drive",
                   f"if=ide,format=raw,snapshot=on,file={image}", "-vga", "none",
                   "-name", "PachaOS Mesa VirGL" if mesa else "PachaOS VirGL Gears", "-display", "gtk,gl=on",
                   "-serial", f"file:{serial}", "-nic", "none", "-no-reboot", "-monitor", "none",
                   *args, "-device", "virtio-gpu-gl-pci,disable-legacy=on,iommu_platform=on,ioeventfd=on"]
        with subprocess.Popen(command) as vm:
            try:
                if interactive:
                    while vm.poll() is None:
                        log = serial.read_bytes()
                        if any(error in log for error in (b"User tasks finished", b"MESA_GEARS_FAIL",
                                                         b"got error from kernel", b"gears session 1 terminated",
                                                         b"GPU fence error", b"root: mesa exited")):
                            raise RuntimeError(f"GPU service stopped, see {serial}")
                        time.sleep(1)
                    if vm.returncode:
                        raise RuntimeError(f"QEMU exited with {vm.returncode}")
                    return
                end = time.monotonic() + 90
                while vm.poll() is None and time.monotonic() < end:
                    if b"User tasks finished" in serial.read_bytes():
                        break
                    time.sleep(0.1)
            finally:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
    log = serial.read_text(errors="replace")
    print(log)
    if mesa:
        if any(failure in log for failure in ("got error from kernel", "MESA_GEARS_FAIL",
                                               "DRM ioctl c0406442:", "GPU fence error")):
            raise RuntimeError("Mesa reported a rendering failure")
        for marker in ("MESA_GEARS_RENDERER virgl (D3D12 (", "MESA_GEARS_DISPLAY_READY", "MESA_GEARS_PASS",
                       "lpr_supervisor: gears workload exited (0)", "gpud: fence completed",
                       "gpud: status=0 shutdown=0", "root: stopped, all service FDs released"):
            if marker not in log:
                raise RuntimeError(f"Missing {marker}")
    else:
        verify(log)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--show", action="store_true", help="Keep the gears running until QEMU closes")
    parser.add_argument("--mesa", action="store_true")
    options = parser.parse_args()
    boot(options.show, options.mesa or options.show)
