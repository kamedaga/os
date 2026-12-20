#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
out=../.artifacts/core/x86
mkdir -p "$out"
zig build-obj platform/paging.zig -target x86_64-freestanding -O ReleaseFast \
    -mno-red-zone -femit-bin="$out/paging.o"
gcc -c tests/x86/start.S -o "$out/start.o"
gcc -Icore -std=c11 -ffreestanding -fno-pic -fno-stack-protector -mno-red-zone \
    -mgeneral-regs-only -O2 -Wall -Wextra -Werror -c tests/x86/privileged.c -o "$out/check.o"
gcc -Icore -std=c11 -ffreestanding -fno-pic -fno-stack-protector -mno-red-zone \
    -mgeneral-regs-only -O2 -Wall -Wextra -Werror -c core/buddy.c -o "$out/buddy.o"
ld -T tests/x86/boot.ld "$out/start.o" "$out/check.o" "$out/paging.o" "$out/buddy.o" -o "$out/boot64"
objcopy -O elf32-i386 "$out/boot64" "$out/boot32"
# isa-debug-exitはゲストが返す番号を左へ1ビットずらし、最下位に1を立てる。
# 起動エラーの終了値1と区別できるよう、成功時はゲストから16を送る。
status=0
timeout 10s /usr/bin/qemu-system-x86_64 -machine pc,accel=tcg -cpu max -m 32M \
    -display none -nodefaults -no-reboot -device isa-debug-exit,iobase=0xf4,iosize=4 \
    -kernel "$out/boot32" || status=$?
if [ "$status" -ne 33 ]; then
    echo "Privileged paging test failed (QEMU exit status $status)" >&2
    exit 1
fi
echo 'QEMU passed CR3 switching, INVLPG and TLB acknowledgement tests'
