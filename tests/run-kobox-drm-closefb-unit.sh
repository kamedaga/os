#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
out=.artifacts/tests/kobox-drm-closefb
mkdir -p "$out"
python3 - "$out" <<'PY'
from pathlib import Path
import sys
source = Path('kobox2/linux-sandbox/kobox/boot/drm_file.c').read_text()
start = source.index('int kobox_linux_drm_close_fb(')
end = source.index('\nint kobox_linux_drm_remove_fb(', start)
Path(sys.argv[1], 'closefb_actual.inc').write_text(source[start:end])
PY
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -I"$out" tests/kobox_drm_closefb_unit.c -o "$out/unit"
"$out/unit"
