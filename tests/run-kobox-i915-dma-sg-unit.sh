#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=.artifacts/tests/kobox-i915-dma-sg
mkdir -p "$out"
sed '/^#include /d' kobox2/linux-sandbox/kobox/boot/i915_dma_sg.c > "$out/i915_dma_sg.inc"
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I "$out" tests/kobox_i915_dma_sg_unit.c -o "$out/unit"
"$out/unit"
