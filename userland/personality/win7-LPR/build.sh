#!/usr/bin/env bash
# Build the Windows 7 launcher and a matching static Linux test ELF.
set -euo pipefail

src_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
personality_dir=$(dirname -- "$src_dir")
repo_dir=$(cd -- "$src_dir/../../.." && pwd)
artifact_dir="$repo_dir/.artifacts/win7-lpr"
out_dir="$artifact_dir/build"
guest=musl
case "${1:-}" in
    "") ;;
    --launcher-only) guest=none ;;
    --dash) guest=dash; out_dir="$artifact_dir/dash-build" ;;
    --dynamic) guest=dynamic; out_dir="$artifact_dir/dynamic-build" ;;
    --busybox) guest=busybox; out_dir="$artifact_dir/busybox-build" ;;
    *) printf 'Usage: %s [--launcher-only|--dash|--busybox|--dynamic]\n' "$0" >&2; exit 2 ;;
esac
mkdir -p -- "$out_dir/fixture"
printf '%s' 'VFS fixture' > "$out_dir/fixture/message.txt"

if [[ $guest == dash ]]; then
    tarball="$artifact_dir/dash-0.5.12.tar.gz"
    if [[ ! -f $tarball ]]; then
        curl --fail --silent --show-error --location \
            https://deb.debian.org/debian/pool/main/d/dash/dash_0.5.12.orig.tar.gz \
            --output "$tarball"
    fi
    printf '%s  %s\n' 6a474ac46e8b0b32916c4c60df694c82058d3297d8b385b74508030ca4a8f28a \
        "$tarball" | sha256sum --check --status
    source_dir="$out_dir/source"
    mkdir -p -- "$source_dir"
    tar -xf "$tarball" -C "$source_dir" --strip-components=1
    (
        cd -- "$source_dir"
        CC='zig cc -target x86_64-linux-musl' CFLAGS='-Os -fno-pie' \
            LDFLAGS='-static -no-pie -Wl,--image-base=0x20000000' ./configure > "$out_dir/dash-config.log" 2>&1
        make clean >> "$out_dir/dash-config.log" 2>&1
        make -j4 > "$out_dir/dash-make.log" 2>&1
    )
    cp -- "$source_dir/src/dash" "$out_dir/dash.elf"
elif [[ $guest == busybox ]]; then
    archive="$artifact_dir/busybox-1.37.0.tar.bz2"
    if [[ ! -f $archive ]]; then
        curl --fail --silent --show-error --location \
            https://busybox.net/downloads/busybox-1.37.0.tar.bz2 --output "$archive"
    fi
    printf '%s  %s\n' 3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4 \
        "$archive" | sha256sum --check --status
    source_dir="$out_dir/source"
    mkdir -p -- "$source_dir"
    tar -xf "$archive" -C "$source_dir" --strip-components=1
    (
        cd -- "$source_dir"
        make allnoconfig > "$out_dir/busybox-config.log" 2>&1
        for option in STATIC LFS MKDIR LS CP MV LN TAR RM CMP READLINK CAT TEST \
            FEATURE_TAR_CREATE FEATURE_TAR_GNU_EXTENSIONS FEATURE_LS_SORTFILES \
            FEATURE_LS_TIMESTAMPS FEATURE_LS_USERNAME FEATURE_LS_FILETYPES FEATURE_PRESERVE_HARDLINKS; do
            sed -i "s/^# CONFIG_$option is not set$/CONFIG_$option=y/" .config
        done
        # Feed defaults for settings newly enabled by these applets.
        make oldconfig < <(yes '') >> "$out_dir/busybox-config.log" 2>&1
        make -j4 CC=musl-gcc \
            EXTRA_CFLAGS="-idirafter /usr/include -idirafter /usr/include/$(gcc -dumpmachine) -fno-pie" \
            EXTRA_LDFLAGS='-no-pie -Wl,-Ttext-segment=0x20000000' \
            > "$out_dir/busybox-make.log" 2>&1
    )
    install -m 0755 -- "$source_dir/busybox" "$out_dir/busybox.elf"
elif [[ $guest == dynamic ]]; then
    mkdir -p -- "$out_dir/lib"
    cp -L -- "${WIN7_MUSL_LOADER:-/lib/ld-musl-x86_64.so.1}" "$out_dir/lib/ld-musl-x86_64.so.1"
    musl-gcc -O2 -fPIC -shared "$src_dir/dynamic-library.c" -o "$out_dir/lib/liblprtest.so"
    musl-gcc -O2 -fPIE -pie "$src_dir/dynamic-guest.c" -L"$out_dir/lib" -llprtest \
        -Wl,-rpath,/lib -o "$out_dir/dynamic.elf"
    cp -- "$repo_dir/userland/fixtures/shell/dash.elf" "$out_dir/dash.elf"
elif [[ $guest == musl ]]; then
    zig cc -target x86_64-linux-musl -static -fno-pie -no-pie -Os -Wl,--image-base=0x20000000 \
        "$src_dir/musl-guest.c" -o "$out_dir/musl.elf"
fi
zydis_dir=$("$repo_dir/pack/scripts/download_zydis.sh")

win_flags=(
    -target x86_64-windows.win7-gnu
    -fno-sanitize=all -ffreestanding -fno-stack-protector -DWIN32_LEAN_AND_MEAN
    -DZYDIS_STATIC_BUILD -DZYDIS_MINIMAL_MODE -DZYDIS_DISABLE_ENCODER
    -DZYDIS_DISABLE_FORMATTER -DZYDIS_DISABLE_SEGMENT -DZYAN_NO_LIBC
    # Use compiler-rt for the ELF parser's memory primitive in the PE build.
    -Dlpr_memset=memset
    -I"$personality_dir/include" -I"$repo_dir/userland/libipc/include" -I"$repo_dir/userland/libpacha/include"
    -I"$personality_dir/linux/runtime" -I"$personality_dir/linux/decoder" -I"$personality_dir/linux/runtime/support"
    -I"$zydis_dir/include" -I"$zydis_dir/src" -I"$zydis_dir/dependencies/zycore/include"
)
win_sources=(
    "$src_dir/musl-host.c"
    "$src_dir/musl-stub.S"
    "$src_dir/signal.c"
    "$src_dir/process.c"
    "$src_dir/console.c"
    "$src_dir/file-metadata.c"
    "$src_dir/patch.c"
    "$src_dir/fork-memory.c"
    "$src_dir/vfs.c"
    "$src_dir/socket.c"
    "$src_dir/thread.c"
    "$personality_dir/linux/runtime/lpr_fd/table.c"
    "$personality_dir/linux/decoder/patch_scan.c"
    "$personality_dir/linux/runtime/support/elf.c"
    "$zydis_dir/src/Decoder.c"
    "$zydis_dir/src/DecoderData.c"
    "$zydis_dir/src/SharedData.c"
    "$personality_dir/linux/runtime/lpr_zpoline.c"
)
objects=()
for source in "${win_sources[@]}"; do
    object="$out_dir/$(basename -- "${source%.*}").obj"
    zig cc "${win_flags[@]}" -c "$source" -o "$object"
    objects+=("$object")
done

for library in kernel32 shell32 ws2_32; do
    llvm-dlltool -m i386:x86-64 -d "$src_dir/$library.def" -l "$out_dir/$library.lib"
done
zig build-lib -target x86_64-windows.win7-gnu -O ReleaseFast -fcompiler-rt \
    -femit-bin="$out_dir/compiler-rt.lib"
lld-link /entry:entry /subsystem:console,6.01 /out:"$out_dir/lpr.exe" \
    "${objects[@]}" "$out_dir/kernel32.lib" "$out_dir/shell32.lib" "$out_dir/ws2_32.lib" "$out_dir/compiler-rt.lib"
if [[ $guest == none ]]; then
    printf '%s\n' "$out_dir/lpr.exe"
    exit 0
fi

if [[ $guest == busybox ]]; then
    iconv -f UTF-8 -t CP932 "$src_dir/busybox-test.cmd" |
        sed 's/$/\r/' > "$out_dir/busybox.cmd"
elif [[ $guest == dynamic ]]; then
    sed 's/$/\r/' "$src_dir/dynamic-test.cmd" > "$out_dir/dynamic.cmd"
else
    {
        printf '%s\r\n' '@echo off' 'cd /d "%~dp0"'
        if [[ $guest == dash ]]; then
            printf '%s\r\n' "lpr.exe dash.elf -c \"printf 'hello from dash\\n'\"" \
                'echo dash exit: %errorlevel%' 'lpr.exe dash.elf -c "exit 7"' \
                'echo dash exit test: %errorlevel%' \
                'lpr.exe dash.elf -c "test -f /fixture/message.txt && test -d /fixture && test ! -f /missing && cd /fixture && test -f message.txt && pwd"' \
                'echo dash VFS exit: %errorlevel%'
        else
            printf '%s\r\n' 'lpr.exe musl.elf' 'echo musl VFS exit: %errorlevel%' \
                'set "root=%TEMP%\win7-lpr-musl-%RANDOM%-%RANDOM%"' \
                'mkdir "%root%" || exit /b 1' \
                'lpr.exe --root "%root%" -- musl.elf write' 'echo writable VFS exit: %errorlevel%'
        fi
    } > "$out_dir/$guest.cmd"
fi
extra_files=()
if [[ $guest == dynamic ]]; then
    extra_files=("$out_dir/dash.elf" -graft-points "lib=$out_dir/lib")
fi
xorriso -as mkisofs -quiet -J -V WIN7_LPR -o "$out_dir/$guest-test.iso.tmp" \
    "$out_dir/lpr.exe" "$out_dir/$guest.elf" "$out_dir/$guest.cmd" \
    "${extra_files[@]}" -graft-points "fixture=$out_dir/fixture"
mv -f -- "$out_dir/$guest-test.iso.tmp" "$out_dir/$guest-test.iso"
printf '%s\n' "$out_dir/$guest-test.iso"
