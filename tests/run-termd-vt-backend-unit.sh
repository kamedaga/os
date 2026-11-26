#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p .artifacts/filecache-tests
/usr/bin/clang -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror \
 -fsanitize=address,undefined -fno-omit-frame-pointer \
 -Iuserland/termd/include -Iuserland/libpacha/include -Iuserland/libipc/include \
 -Iuserland/libfiled_client/include -Ikobox2/protocol/include -Ikobox2/protocol/generated/include \
 tests/termd_vt_backend_unit.c -o .artifacts/filecache-tests/termd-vt-backend
.artifacts/filecache-tests/termd-vt-backend
