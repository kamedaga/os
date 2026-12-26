#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cache="$here/../../.artifacts/capsule-cli"
mkdir -p "$cache"
if [[ -z ${LIBYAML_SOURCE:-} ]]; then
    archive="$cache/yaml.tar.gz"
    if [[ ! -f $archive ]]; then
        curl -fsSL https://deb.debian.org/debian/pool/main/liby/libyaml/libyaml_0.2.5.orig.tar.gz -o "$archive.tmp"
        mv "$archive.tmp" "$archive"
    fi
    echo "fa240dbf262be053f3898006d502d514936c818e422afdcf33921c63bed9bf2e  $archive" | sha256sum -c -
    LIBYAML_SOURCE="$cache/libyaml-0.2.5"
    if [[ ! -d $LIBYAML_SOURCE ]]; then tar xzf "$archive" -C "$cache"; fi
fi
# 上流のソースは無編集でリンクする。YAML依存はLinux用CLIに限定する。
musl-gcc -fPIE -pie -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I"$LIBYAML_SOURCE/include" -DYAML_VERSION_MAJOR=0 -DYAML_VERSION_MINOR=2 \
    -DYAML_VERSION_PATCH=5 '-DYAML_VERSION_STRING="0.2.5"' \
    "$here/main.c" "$here/network.c" "$here/topology.c" "$here/uplink.c" "$here/image.c" "$here/config.c" "$LIBYAML_SOURCE"/src/{api,reader,scanner,parser,loader}.c -o "$1"
