#!/usr/bin/env bash
# lpr_seccomp_bpf against fixed cases and the host Linux kernel's seccomp.
set -euo pipefail
repo_root="$(cd "$(dirname "$0")/../../../.." && pwd)"
cd "$repo_root"
out=.artifacts/lpr-tests
mkdir -p "$out"
includes=(-Iuserland/personality/linux/runtime -Iuserland/libipc/include -Iuserland/libpacha/include)
# The runtime is freestanding: the object must need nothing from outside.
/usr/bin/clang -std=c11 -O2 -ffreestanding -fno-builtin -fPIC -Wall -Wextra -Werror \
  "${includes[@]}" -c userland/personality/linux/runtime/lpr_seccomp_bpf.c -o "$out/seccomp-bpf.o"
undefined=$(nm -u "$out/seccomp-bpf.o")
[[ -z $undefined ]] || { echo "lpr_seccomp_bpf.o needs: $undefined" >&2; exit 1; }
/usr/bin/clang -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
  "${includes[@]}" userland/personality/linux/tests/seccomp_bpf_test.c \
  userland/personality/linux/runtime/lpr_seccomp_bpf.c -o "$out/seccomp-bpf"
ASAN_OPTIONS=detect_leaks=0 "$out/seccomp-bpf" "$@"
