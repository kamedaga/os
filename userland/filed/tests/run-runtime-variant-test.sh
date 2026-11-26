#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Usage: run-runtime-variant-test.sh [RUNTIME]   (default .artifacts/lpr/default.so)
set -euo pipefail
repo_root="$(cd "$(dirname "$0")/../../.." && pwd)"
cd "$repo_root"
runtime="${1:-.artifacts/lpr/default.so}"
out=.artifacts/fs-cutover-filed-tests
mkdir -p "$out"
"${CC:-/usr/bin/clang}" -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer \
  -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -Ikobox2/protocol/include -Ikobox2/protocol/generated/include \
  -Iuserland/filed/include -Iuserland/libipc/include -Iuserland/libpacha/include \
  -Iuserland/personality/include -Iuserland/storage/include \
  -Iuserland/personality/linux/decoder -Iuserland/filed/src \
  userland/filed/tests/runtime_variant_test.c \
  userland/filed/src/exec/linux_lpr/runtime_variant.c \
  userland/filed/src/exec/linux_lpr/elf.c userland/filed/src/code_ranges.c \
  -o "$out/runtime-variant-test"
"$out/runtime-variant-test" "$runtime"
