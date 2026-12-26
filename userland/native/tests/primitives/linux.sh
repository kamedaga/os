#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
repo="$(realpath ../../../..)"
out="$repo/.artifacts/primitives"
kernel="$repo/.artifacts/compare/linux/boot/vmlinuz-virt"
mkdir -p "$out/ramfs/dev"
musl-gcc -O2 -Wall -Werror -static linux.c -o "$out/ramfs/init"
(cd "$out/ramfs"; find . | cpio -o -H newc --owner=0:0 >"$out/initrd")
for i in 1 2 3; do
    for count in 1 2 4; do
        log="$out/linux-$i-$count.log"
        timeout 20 qemu-system-x86_64 -machine q35,accel=kvm,kernel-irqchip=split \
            -cpu host -m 2048M -smp "$count" -display none -nic none -no-reboot \
            -monitor none -kernel "$kernel" -initrd "$out/initrd" \
            -append "console=ttyS0 quiet panic=1" -serial "file:$log"
        grep -q PRIMITIVES_DONE "$log"
        awk -v i="$i" -v n="$count" '$1=="NS" {print i,n,$2,$3,$4+0}' "$log"
    done
done
