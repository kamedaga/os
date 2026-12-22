#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
include="$here/../../../kobox2/linux-sandbox/security/selinux/include"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cc -O2 -Wall -Wextra -I"$include" "$here/compile.c" -lsepol -o "$work/compile"
for source in "$here/storage.cil" "$@"; do
    cat -- "$source"
    printf '\n'
done > "$work/storage.cil"
"$work/compile" < "$work/storage.cil"
