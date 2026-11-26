#!/usr/bin/env bash
set -euo pipefail
repo_root="$(cd "$(dirname "$0")/../../../.." && pwd)"
cd "$repo_root"
out=.artifacts/lpr-tests
mkdir -p "$out"
/usr/bin/clang -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -DLPR_ISOLATED=1 \
  -fsanitize=address,undefined -fno-omit-frame-pointer \
  -Iuserland/personality/include -Iuserland/personality/linux/runtime \
  -Iuserland/libpacha/include -Iuserland/libipc/include -Iuserland/filed/include \
  -Iuserland -Ikobox2/protocol/include -Ikobox2/protocol/generated/include \
  -Iuserland/unixd/include -Iuserland/netd/include -Iuserland/termd/include \
  -Iuserland/gpud/include -Iuserland/inputd/include -Iuserland/lpr_supervisor/include \
  -idirafter musl/pachaos/include \
  userland/personality/linux/tests/isolation_nested_test.c \
  userland/personality/linux/runtime/lpr_isolation.c \
  -o "$out/isolation-nested"
ASAN_OPTIONS=detect_leaks=0 "$out/isolation-nested"
