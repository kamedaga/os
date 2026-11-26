#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=.artifacts/pacha-run
mkdir -p "$out"
x86_64-linux-musl-gcc -static -O2 -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -mno-red-zone \
  -Iuserland/personality/include -Iuserland/filed/include -Iuserland/libipc/include \
  -Ikobox2/protocol/include -Ikobox2/protocol/generated/include \
  userland/pacha_run/main.c -o "$out/pacha-run"
