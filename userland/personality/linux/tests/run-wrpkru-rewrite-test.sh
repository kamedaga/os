#!/usr/bin/env bash
set -euo pipefail
repo_root="$(cd "$(dirname "$0")/../../../.." && pwd)"
cd "$repo_root"
out=.artifacts/lpr-tests
mkdir -p "$out"
zydis="$(bash pack/scripts/download_zydis.sh)"
/usr/bin/clang -std=c11 -O2 -Wall -Wextra -Werror \
  -DZYDIS_STATIC_BUILD -DZYDIS_MINIMAL_MODE -DZYDIS_DISABLE_ENCODER \
  -DZYDIS_DISABLE_FORMATTER -DZYDIS_DISABLE_SEGMENT -DZYAN_NO_LIBC \
  -Iuserland/personality/include -Iuserland/personality/linux/decoder \
  -Iuserland/libpacha/include -Iuserland/libipc/include \
  -Ikobox2/protocol/include -Ikobox2/protocol/generated/include \
  -I"$zydis/include" -I"$zydis/src" -I"$zydis/dependencies/zycore/include" \
  userland/personality/linux/tests/wrpkru_rewrite_test.c \
  userland/personality/linux/decoder/patch_scan.c \
  "$zydis/src/Decoder.c" "$zydis/src/DecoderData.c" "$zydis/src/SharedData.c" \
  -o "$out/wrpkru-rewrite"
"$out/wrpkru-rewrite"
