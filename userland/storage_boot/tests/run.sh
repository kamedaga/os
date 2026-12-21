#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
out="${1:-.artifacts/storage-boot-tests}"
mkdir -p "$out"
"${CC:-clang}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -Ikobox2/protocol/{include,generated/include} \
  userland/storage_boot/{tests/rootfs,src/reader}.c userland/kobox2_owner/vfs.c kobox2/protocol/src/filesystem.c \
  -o "$out/reader"
"$out/reader"
"${CC:-clang}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  userland/storage_boot/{tests,src}/relocate.c -o "$out/relocate"
"$out/relocate"
