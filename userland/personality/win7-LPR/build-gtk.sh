#!/usr/bin/env bash
set -euo pipefail
src_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo_dir=$(cd -- "$src_dir/../../.." && pwd)
artifact="$repo_dir/.artifacts/win7-lpr"
fixture="${1:-$repo_dir/.artifacts/userland-fixtures/alpine-xfce-root}"
musl="${2:-$repo_dir/.artifacts/third_party/alpine-xfce-v3.22-x86_64/musl-1.2.5-r12.apk}"
overlay="${3:-$repo_dir/.artifacts/build/pine2-gtk-toolchain}"
out="$artifact/gtk-build"
coreutils="$repo_dir/.artifacts/userland-fixtures/gnu-coreutils-root"
if [[ ! -x "$coreutils/usr/bin/coreutils" ]]; then
    bash "$repo_dir/tools/download_wsl_gnu_coreutils.sh"
fi
mkdir -p -- "$out"
stage=$(mktemp -d "$out/stage.XXXXXX")
python3 "$src_dir/stage-gtk.py" "$fixture" "$musl" "$stage" --overlay "$overlay" --coreutils "$coreutils"
"$src_dir/build.sh" --dash
cp -- "$artifact/dash-build/lpr.exe" "$artifact/dash-build/dash.elf" "$stage/"
printf '%s\r\n' '@echo off' \
    '"%~dp0lpr.exe" --env PATH=/usr/bin:/bin --env DISPLAY=127.0.0.1:0 --env GDK_BACKEND=x11 --env GSETTINGS_BACKEND=memory "%~dp0dash.elf" -i %*' \
    > "$stage/dash.cmd"
ln -- "$stage/gtk3-demo.elf" "$stage/gtk3-demo"
chmod 0755 -- "$stage/gtk3-demo.elf"
zig cc -target x86_64-linux-musl -static -fno-pie -no-pie -Os \
    -Wl,--image-base=0x20000000 "$src_dir/x11-probe.c" -o "$stage/x11-probe.elf"
zig cc -target x86_64-linux-musl -static -fno-pie -no-pie -Os -pthread \
    -Wl,--image-base=0x20000000 "$src_dir/thread-probe.c" -o "$stage/thread-probe.elf"
zig cc -target x86_64-linux-musl -static -fno-pie -no-pie -Os -pthread \
    -Wl,--image-base=0x20000000 "$src_dir/io-probe.c" -o "$stage/io-probe.elf"
zig cc -target x86_64-linux-musl -static -fno-pie -no-pie -Os -pthread \
    -Wl,--image-base=0x20000000 "$src_dir/signal-probe.c" -o "$stage/signal-probe.elf"
printf '%s\r\n' '@echo off' '"%~dp0lpr.exe" "%~dp0signal-probe.elf"' \
    'echo Signal probe exit: %errorlevel%' > "$stage/sigprobe.cmd"
zig cc -target x86_64-linux-musl -static -fno-pie -no-pie -Os \
    -Wl,--image-base=0x20000000 "$src_dir/exec-probe.c" -o "$stage/exec-probe.elf"
printf '%s\r\n' '@echo off' 'setlocal' 'set "work=%TEMP%\win7-lpr-exec-%RANDOM%-%RANDOM%"' \
    'mkdir "%work%" || exit /b 1' 'copy /y "%~dp0exec-probe.elf" "%work%\next.elf" >nul || exit /b 1' \
    '"%~dp0lpr.exe" --root "%work%" -- "%~dp0exec-probe.elf"' \
    'echo Exec probe exit: %errorlevel%' > "$stage/execprobe.cmd"
zig cc -target x86_64-linux-musl -static -fno-pie -no-pie -Os -pthread \
    -Wl,--image-base=0x20000000 "$src_dir/vfork-probe.c" -o "$stage/vfork-probe.elf"
printf '%s\r\n' '@echo off' 'setlocal' 'set "work=%TEMP%\win7-lpr-fork-%RANDOM%-%RANDOM%"' \
    'mkdir "%work%" || exit /b 1' \
    'set "tls="' 'set "caller="' 'if "%1"=="thread" set "caller=thread"' \
    'if "%1"=="--tls-veh" set "tls=--tls-veh"' \
    '"%~dp0lpr.exe" %tls% --env FORK_TEST=provided --root "%work%" -- "%~dp0vfork-probe.elf" fork %caller%' \
    'echo fork probe exit: %errorlevel%' > "$stage/forkprobe.cmd"
printf '%s\r\n' '@echo off' 'setlocal' 'set "work=%TEMP%\win7-lpr-vfork-%RANDOM%-%RANDOM%"' \
    'mkdir "%work%" || exit /b 1' 'copy /y "%~dp0vfork-probe.elf" "%work%\next.elf" >nul || exit /b 1' \
    '"%~dp0lpr.exe" --root "%work%" -- "%~dp0vfork-probe.elf"' \
    'echo vfork probe exit: %errorlevel%' > "$stage/vforkprobe.cmd"
printf '%s\r\n' '@echo off' '"%~dp0lpr.exe" "%~dp0io-probe.elf"' \
    'echo I/O probe exit: %errorlevel%' > "$stage/ioprobe.cmd"
printf '%s\r\n' '@echo off' 'cd /d "%~dp0"' 'lpr.exe thread-probe.elf' \
    'echo thread probe exit: %errorlevel%' > "$stage/thread.cmd"
printf '%s\r\n' '@echo off' 'cd /d "%~dp0"' 'lpr.exe x11-probe.elf' \
    'echo X11 probe exit: %errorlevel%' > "$stage/x11.cmd"
sed 's/$/\r/' "$src_dir/gtk-test.cmd" > "$stage/gtk.cmd"
printf '%s\r\n' '@echo off' 'cd /d "%~dp0"' \
    'lpr.exe --profile %* --env DISPLAY=127.0.0.1:0 --env GDK_BACKEND=x11 --env GSETTINGS_BACKEND=memory gtk3-demo.elf --run=assistant --autoquit' \
    'echo GTK benchmark exit: %errorlevel%' > "$stage/gtkbench.cmd"
find "$stage" -type f -printf '%m %P\0' > "$stage/.lpr-permissions"
xorriso -as mkisofs -quiet -J -iso-level 3 -V WIN7_LPR_GTK \
    -o "$out/gtk-test.iso.tmp" "$stage"
mv -f -- "$out/gtk-test.iso.tmp" "$out/gtk-test.iso"
printf '%s\n' "$out/gtk-test.iso"
