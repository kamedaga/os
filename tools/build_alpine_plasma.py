#!/usr/bin/env python3
"""Build a locked Plasma Wayland layer without copying another desktop rootfs."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "pack/scripts"))
from alpine_packages import DEFAULT_MIRROR, ensure_package, extract_apk, read_lock
from rootfs_overlay import deduplicate, library_view

LOCK = ROOT / "tools/manifests/alpine-plasma-v3.22-x86_64.lock"
FIXTURES = ROOT / ".artifacts/userland-fixtures"
SHARED = [FIXTURES / "alpine-mesa-root", FIXTURES / "alpine-clang-root"]
REQUIRED = (
    "usr/bin/startplasma-wayland", "usr/bin/kwin_wayland",
    "usr/bin/kwin_wayland_wrapper", "usr/bin/plasmashell",
    "usr/bin/kded6", "usr/bin/konsole", "usr/bin/dolphin",
    "usr/bin/systemsettings", "usr/bin/kwrite", "usr/bin/kcalc", "usr/bin/khelpcenter",
    "usr/bin/kscreen-console", "usr/bin/plasma-systemmonitor", "usr/bin/kinfocenter",
    "usr/bin/ark", "usr/bin/spectacle", "usr/bin/gwenview", "usr/bin/okular",
    "usr/bin/firefox", "usr/lib/firefox/firefox", "usr/lib/firefox/libxul.so",
    "usr/lib/ibus/ibus-engine-anthy",
    "usr/lib/libexec/polkit-kde-authentication-agent-1",
    "usr/lib/libexec/org_kde_powerdevil",
    "usr/lib/qt6/plugins/plasma/kcms/systemsettings/kcm_kscreen.so",
    "usr/lib/qt6/plugins/plasma/kcms/systemsettings/kcm_pulseaudio.so",
    "usr/lib/qt6/plugins/plasma/kcms/systemsettings/kcm_bluetooth.so",
    "usr/lib/qt6/plugins/plasma/kcms/systemsettings/kcm_powerdevilprofilesconfig.so",
    "usr/lib/qt6/plugins/plasma/kcms/systemsettings_qwidgets/kcm_networkmanagement.so",
    "usr/bin/gio-querymodules", "usr/bin/gtk-query-immodules-3.0",
    "usr/bin/gdk-pixbuf-query-loaders",
    "usr/bin/dbus-run-session", "usr/bin/dbus-daemon",
    "sbin/udevd",
    "usr/lib/polkit-1/polkitd",
    "usr/libexec/elogind/elogind", "usr/bin/Xwayland",
    "usr/share/wayland-sessions/plasma.desktop",
    "usr/share/dbus-1/system-services/org.freedesktop.login1.service",
    "usr/share/plasma/plasmoids/org.kde.plasma.kickoff/metadata.json",
    "usr/share/plasma/desktoptheme/breeze-light/colors",
    "etc/skel/.config/plasmarc",
)


def run(*args: str | Path, **kwargs):
    try:
        return subprocess.run([str(arg) for arg in args], check=True, **kwargs)
    except subprocess.CalledProcessError as error:
        if error.stdout:
            print(error.stdout, file=sys.stderr)
        raise


def build_module_caches(runtime: Path, loader: Path, library_path: str) -> None:
    # APK triggers normally index the installed modules. Without that index
    # GTK can fall back to builtins and miss input methods entirely. Use the
    # exact locked guest tools and libraries rather than host module metadata.
    for tool, pattern, cache_name in (
        ("gdk-pixbuf-query-loaders", "usr/lib/gdk-pixbuf-2.0/*/loaders", "loaders.cache"),
        ("gtk-query-immodules-3.0", "usr/lib/gtk-3.0/*/immodules", "immodules.cache"),
    ):
        for directory in sorted(runtime.glob(pattern)):
            modules = sorted(directory.glob("*.so"))
            result = run(loader, "--library-path", library_path,
                         runtime / "usr/bin" / tool, *modules,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            for module in modules:
                if f'"{module}"' not in result.stdout:
                    raise SystemExit(f"{tool} did not index {module}: {result.stderr}")
            # Query tools emit absolute module filenames. The build directory
            # must never leak into the installed cache or the runtime image.
            text = result.stdout.replace(str(runtime) + "/", "/")
            (directory.parent / cache_name).write_text(text)
    directory = runtime / "usr/lib/gio/modules"
    if directory.is_dir():
        run(loader, "--library-path", library_path,
            runtime / "usr/bin/gio-querymodules", directory)
        cache = directory / "giomodule.cache"
        modules = sorted(directory.glob("*.so"))
        text = cache.read_text() if cache.is_file() else ""
        if any(module.name + ":" not in text for module in modules):
            raise SystemExit("GIO module cache did not index the installed modules")


def build_icon_caches(runtime: Path) -> None:
    # APK triggers are disabled for this layer. GTK otherwise walks the icon
    # directories on each application launch. Index this layer's actual assets
    # before deduplication, just as the live desktop bundle does for its subset.
    for index in sorted((runtime / "usr/share/icons").glob("*/index.theme")):
        run("/usr/bin/gtk-update-icon-cache", "--force", "--index-only", index.parent)
        run("/usr/bin/gtk-update-icon-cache", "--validate", index.parent)


def build(output: Path) -> None:
    loader = FIXTURES / "lpr-linux-musl-libc.so"
    for required in [*SHARED, loader]:
        if not required.exists():
            raise SystemExit(f"missing shared runtime: {required}; build the Mesa/clang fixtures first")
    _, packages = read_lock(LOCK)
    cache = ROOT / ".artifacts/third_party/alpine-plasma-v3.22-x86_64"
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="plasma-build-", dir=output.parent) as temporary:
        work = Path(temporary)
        runtime = work / "runtime"
        runtime.mkdir()
        for package in packages:
            apk = ensure_package(package, mirror=os.environ.get("ALPINE_MIRROR", DEFAULT_MIRROR),
                                 branch="v3.22", arch="x86_64", cache=cache)
            extract_apk(apk, runtime)

        # Share only the existing approved Mesa build. Do not patch any OSS here.
        gallium = "usr/lib/libgallium-25.1.9.so"
        record = SHARED[0] / "usr/share/pacha/mesa-virgl-build.txt"
        from alpine_packages import digest
        patch = ROOT / "patches/mesa/0001-virgl-cache-render-target-sampler-view.patch"
        provenance = record.read_text().splitlines()
        if not any(line.split()[0] == digest(patch) for line in provenance if line.split()):
            raise SystemExit("shared Mesa does not record the approved cache patch")
        if not any(line.split()[0] == digest(SHARED[0] / gallium)
                   and line.split()[-1].endswith("/libgallium-25.1.9.so")
                   for line in provenance if len(line.split()) >= 2):
            raise SystemExit("shared Mesa Gallium differs from its build record")
        if not (runtime / gallium).is_file():
            raise SystemExit("Plasma lock no longer matches the shared Mesa version")
        shutil.copy2(SHARED[0] / gallium, runtime / gallium)

        # These paths belong to canonical pack artifacts, as in the Xfce layer.
        for relative in ("bin/sh", "lib/ld-musl-x86_64.so.1", "lib/libc.musl-x86_64.so.1",
                         "etc/ssl/cert.pem", "etc/ssl/certs/ca-certificates.crt"):
            (runtime / relative).unlink(missing_ok=True)
        for pattern in (".pre-*", ".post-*", ".trigger*"):
            for script in runtime.glob(pattern):
                script.unlink()
        # Keep upstream D-Bus, elogind, udev and PAM configuration. No package
        # scripts or init services execute on the host during materialization.
        destination = runtime / "usr/share/pacha/plasma-packages.lock"
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(LOCK, destination)
        # The adaptive theme has no colors file. KSvg repeatedly probes that
        # missing path while preparing SVGs; the bundled light theme supplies
        # a fixed palette and keeps the first launcher expansion inexpensive.
        # Seed new profiles; startplasma's generated look-and-feel defaults
        # otherwise take precedence over a system-wide XDG theme default.
        plasma_defaults = runtime / "etc/skel/.config/plasmarc"
        plasma_defaults.parent.mkdir(parents=True, exist_ok=True)
        plasma_defaults.write_text("[Theme]\nname=breeze-light\n")
        launcher = runtime / "sbin/pacha-plasma-session"
        launcher.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / "userland/fixtures/linux/plasma-session.sh", launcher)
        launcher.chmod(0o755)
        (runtime / "sbin/init").symlink_to("../bin/busybox")
        boot = runtime / "sbin/pacha-boot-session"
        boot.write_text(
            '#!/bin/sh\n'
            'profile=$(/bin/busybox cat /etc/pacha_boot_profile 2>/dev/null || true)\n'
            'case "$profile" in *console-shell*) exec /bin/bash --noprofile --norc -i ;; esac\n'
            'exec /sbin/pacha-plasma-session\n'
        )
        boot.chmod(0o755)
        # Keep the requested development VM timezone across fixture rebuilds.
        timezone = "Asia/Tokyo"
        if not (runtime / "usr/share/zoneinfo" / timezone).is_file():
            raise SystemExit(f"missing timezone data: {timezone}")
        localtime = runtime / "etc/localtime"
        localtime.unlink(missing_ok=True)
        localtime.symlink_to(f"/usr/share/zoneinfo/{timezone}")
        (runtime / "etc/timezone").write_text(timezone + "\n")
        # KWin's Xwayland wrapper expects the system X11 socket directory;
        # Alpine normally creates it through tmpfiles before the user session.
        (runtime / "etc/inittab").write_text(
            "::sysinit:/bin/busybox mkdir -p /tmp/.X11-unix\n"
            "::sysinit:/bin/busybox chmod 1777 /tmp/.X11-unix\n"
            # libudev selects its monitor group when the session opens it.
            # Start eudev first so later device announcements stay enabled.
            "::sysinit:/bin/busybox env SYSTEMD_DEVICE_VERIFY_SYSFS=0 "
            "/sbin/udevd --daemon --resolve-names=never\n"
            "::respawn:/sbin/pacha-boot-session\n")

        libraries = work / "libraries"
        library_view(libraries, [runtime, *SHARED])
        # The flat library view changes private-library lookup paths. Supply
        # these for host checks; the guest keeps the upstream library layout.
        library_path = ":".join(str(path) for path in (
            libraries, runtime / "usr/lib/libproxy", runtime / "usr/lib/pulseaudio",
            runtime / "usr/lib/elogind", runtime / "usr/lib/firefox"))
        # APK post-install scripts are deliberately not run. Materialize the
        # standard BusyBox applets that upstream session scripts call by name.
        # Match the existing fixture approach: only install applets required
        # by desktop scripts. GNU coreutils owns cat, sleep, etc. in the pack.
        for name in ("bin/grep", "bin/sed", "bin/hostname",
                     "usr/bin/pgrep", "usr/bin/pkill"):
            entry = runtime / name
            if entry.exists() or entry.is_symlink():
                continue
            entry.parent.mkdir(parents=True, exist_ok=True)
            entry.symlink_to(os.path.relpath(runtime / "bin/busybox", entry.parent))
        report = []
        for relative in REQUIRED:
            path = runtime / relative
            # Some distro entry points (kinfocenter) are absolute symlinks.
            # Resolve those inside the guest tree during host validation.
            if path.is_symlink() and os.readlink(path).startswith("/"):
                path = runtime / os.readlink(path).lstrip("/")
            if not path.is_file():
                raise SystemExit(f"missing Plasma runtime /{relative}")
            if path.read_bytes()[:4] == b"\x7fELF":
                result = run(loader, "--library-path", library_path, "--list", path,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                report.append(f"--- /{relative} ---\n{result.stdout}")
        # Qt loads these plugins dynamically; DT_NEEDED of the applications
        # alone does not cover their dependencies.
        plugins = sorted((runtime / "usr/lib/qt6/plugins/platforms").glob("*wayland*.so"))
        if not plugins:
            raise SystemExit("missing Qt6 Wayland platform plugins")
        for plugin in plugins:
            result = run(loader, "--library-path", library_path, "--list", plugin,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            report.append(f"--- /{plugin.relative_to(runtime)} ---\n{result.stdout}")
        (runtime / "usr/share/pacha/plasma-loader-check.txt").write_text("\n".join(report))

        env = dict(os.environ)
        env.pop("SOURCE_DATE_EPOCH", None)
        run("/usr/bin/fc-cache", "--really-force", "--system-only",
            f"--sysroot={runtime}", "/usr/share/fonts", env=env)
        build_icon_caches(runtime)
        build_module_caches(runtime, loader, library_path)
        run("/usr/bin/update-mime-database", runtime / "usr/share/mime",
            env=dict(env, XDG_DATA_DIRS=str(runtime / "usr/share")))
        schemas = runtime / "usr/share/glib-2.0/schemas"
        if schemas.is_dir():
            run(loader, "--library-path", library_path,
                runtime / "usr/bin/glib-compile-schemas", schemas)

        deduplicate(runtime, SHARED)
        if output.exists():
            shutil.rmtree(output)
        runtime.rename(output)
    print(f"built Plasma Wayland layer: {output} ({len(packages)} locked APKs)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", nargs="?", type=Path,
                        default=FIXTURES / "alpine-plasma-root")
    args = parser.parse_args()
    build(args.output.resolve())
