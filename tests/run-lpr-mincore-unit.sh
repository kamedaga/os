#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=${LPR_MINCORE_TEST_OUT:-.artifacts/perf/ff-plasma/p2/unit}
mkdir -p "$out"
includes=()
for module in libipc libpacha personality filed termd gpud inputd netd unixd lpr_supervisor; do
  includes+=("-Iuserland/$module/include")
done
"${CC:-clang}" -std=c11 -O2 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer \
  "${includes[@]}" -Iuserland/personality/linux/runtime -Iuserland -Ikobox2/protocol/include \
  -Ikobox2/protocol/generated/include -Imusl/pachaos/include \
  ${MINCORE_SOURCE:+-DMINCORE_SOURCE=\"$MINCORE_SOURCE\"} \
  tests/lpr_mincore_unit.c userland/personality/linux/runtime/lpr_mincore_store.S -o "$out/unit"
MINCORE_FILE="$out/file" "$out/unit"
