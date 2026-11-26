#!/usr/bin/env bash
# Build unmodified ConsoleKit2 with its upstream cookie-based session tracking.
set -euo pipefail
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo"
out="${1:-$repo/.artifacts/userland-fixtures/consolekit-root}"
[[ "$out" == /* ]] || out="$repo/$out"
lock=tools/manifests/alpine-consolekit-build-v3.22-x86_64.lock
cache=.artifacts/third_party/alpine-consolekit-build-v3.22-x86_64
archive=.artifacts/third_party/consolekit2/ConsoleKit2-1.2.6.tar.gz
source_digest=d41224129c5a689469ebd8fe87e34c4a76afdb7b2f6201eb246320262ea5a942
mkdir -p .artifacts/build "$(dirname "$archive")" "$(dirname "$out")"
if ! echo "$source_digest  $archive" | sha256sum --check --status 2>/dev/null; then
    curl -fsSL https://codeload.github.com/ConsoleKit2/ConsoleKit2/tar.gz/refs/tags/1.2.6 \
        -o "$archive.download"
    echo "$source_digest  $archive.download" | sha256sum --check --status
    mv "$archive.download" "$archive"
fi
work="$(mktemp -d "$repo/.artifacts/build/consolekit2.XXXXXX")"
trap 'rm -rf "$work"' EXIT
python3 pack/scripts/alpine_packages.py materialize --lock "$lock" \
    --cache "$cache" --output "$work/root"
mkdir -p "$work/source" "$work/build" "$work/install"
tar -xzf "$archive" --strip-components=1 -C "$work/source"
printf 'root:x:0:0:root:/root:/bin/sh\n' > "$work/root/etc/passwd"
printf 'root:x:0:\n' > "$work/root/etc/group"

# The build sees a private Alpine toolchain, never the host's sysfs/VT setup.
# Autotools may generate files; none of the upstream implementation is patched.
bwrap --unshare-user --uid 0 --gid 0 --unshare-pid \
    --bind "$work/root" / --dev /dev --proc /proc --tmpfs /tmp \
    --bind "$work/source" /src --bind "$work/build" /build \
    --bind "$work/install" /install --chdir /src --clearenv \
    --setenv PATH /usr/bin:/bin:/usr/sbin:/sbin --setenv HOME /root \
    --setenv LC_ALL C.UTF-8 --setenv BUILD_JOBS "${PACGO_BUILD_JOBS:-2}" \
    /bin/sh -ec '
        /bin/busybox --install -s
        NOCONFIGURE=1 ./autogen.sh
        cd /build
        /src/configure --prefix=/usr --sysconfdir=/etc --localstatedir=/var \
            --with-rundir=/run --with-pid-file=/run/ConsoleKit/pid \
            --disable-libcgmanager --disable-pam-module --disable-selinux \
            --disable-introspection --disable-docbook-docs --disable-gtk-doc \
            --disable-maintainer-mode --enable-libudev --enable-libdrm \
            --enable-libevdev --enable-polkit
        make -j"$BUILD_JOBS"
        make DESTDIR=/install install
    '
grep -Fxq '/* #undef HAVE_CGMANAGER */' "$work/build/config.h"
for feature in LIBUDEV LIBDRM LIBEVDEV POLKIT; do
    grep -Fxq "#define HAVE_$feature 1" "$work/build/config.h"
done
python3 - "$work" "$repo/$archive" "$out" "$repo/$lock" <<'PY'
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

work, archive, output, lock = map(Path, sys.argv[1:])
repo = Path.cwd()
sys.path.insert(0, str(repo / "tools"))
from rootfs_overlay import deduplicate, library_view

with tarfile.open(archive) as source:
    for member in source:
        if member.isfile() and Path(member.name).suffix in (".c", ".h", ".ac", ".am"):
            relative = Path(member.name).relative_to("ConsoleKit2-1.2.6")
            if source.extractfile(member).read() != (work / "source" / relative).read_bytes():
                raise SystemExit(f"upstream implementation changed: {relative}")
runtime = work / "install"
fixtures = repo / ".artifacts/userland-fixtures"
libraries = work / "libraries"
library_view(libraries, [runtime, fixtures / "alpine-plasma-root",
                        fixtures / "alpine-mesa-root", fixtures / "alpine-clang-root"])
for relative in ("usr/sbin/console-kit-daemon", "usr/bin/ck-launch-session",
                 "usr/libexec/ck-collect-session-info"):
    subprocess.run([str(fixtures / "lpr-linux-musl-libc.so"), "--library-path",
                    str(libraries), "--list", str(runtime / relative)], check=True)
for relative in ("usr/include", "usr/lib/pkgconfig", "usr/share/gtk-doc", "usr/share/man"):
    shutil.rmtree(runtime / relative, ignore_errors=True)
for path in (runtime / "usr/lib").glob("*.la"):
    path.unlink()
licenses = runtime / "usr/share/licenses/ConsoleKit2"
licenses.mkdir(parents=True, exist_ok=True)
for name in ("COPYING", "AUTHORS"):
    shutil.copy2(work / "source" / name, licenses / name)
record = runtime / "usr/share/pacha/consolekit-build.txt"
record.parent.mkdir(parents=True, exist_ok=True)
record.write_text("ConsoleKit2 1.2.6; unmodified source\n"
                  f"source-sha256 {hashlib.sha256(archive.read_bytes()).hexdigest()}\n"
                  f"build-lock-sha256 {hashlib.sha256(lock.read_bytes()).hexdigest()}\n"
                  "cgmanager disabled; libudev/libdrm/libevdev/polkit enabled\n")
deduplicate(runtime, [])
if output.exists():
    shutil.rmtree(output)
runtime.rename(output)
print(f"built ConsoleKit2 runtime: {output}")
PY
