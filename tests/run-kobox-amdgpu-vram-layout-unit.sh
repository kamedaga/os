#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=.artifacts/tests/kobox-amdgpu-vram-layout
mkdir -p "$out"
python3 - "$out" <<'PY'
from pathlib import Path
import sys
s=Path('kobox2/linux-sandbox/kobox/gem/drm_mapping.c').read_text()
a=s.index('static bool vram_pages_in_one_pci_bar(')
b=s.index('\nstatic int map_amdgpu_pages(',a)
Path(sys.argv[1],'amdgpu_vram_layout_actual.inc').write_text(s[a:b])
PY
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 -I"$out" tests/kobox_amdgpu_vram_layout_unit.c -o "$out/unit"
"$out/unit"
