#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
repo="$(realpath ../../../../../..)"
d="$repo/.artifacts/compare"
mkdir -p "$d/initramfs"/{dev,root}
if ! test -e "$d/linux/boot/vmlinuz-virt"; then
    a="${LPR_ALPINE:-$(realpath "$repo"/.artifacts/pine2-base-root.*)}"
    mkdir -p "$d/linux"
    unshare --user --map-root-user "$a/lib/ld-musl-x86_64.so.1" --library-path "$a/lib:$a/usr/lib" \
        "$a/sbin/apk" --root "$d/linux" --keys-dir "$a/etc/apk/keys" --repositories-file "$a/etc/apk/repositories" \
        add --initdb --no-scripts --no-progress linux-virt
fi
musl-gcc -static -O2 -Wall -Werror init.c -o "$d/initramfs/init"
musl-gcc -static -O2 -Wall -Werror bench.c -o "$d/bench"
for mod in crc32c_generic nvme-core nvme crc16 mbcache jbd2 ext4; do
    gzip -dc "$(find "$d/linux/lib/modules" -name "$mod.ko.gz" -print -quit)" >"$d/initramfs/$mod"
done
(cd "$d/initramfs"; find . | cpio -o -H newc --owner=0:0 >"$d/initrd")
python3 -B compare.py prepare
