#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=.artifacts/tests/kobox-drm-property-visibility
mkdir -p "$out"
python3 - "$out" <<'PY'
from pathlib import Path
import sys
s=Path('kobox2/linux-sandbox/kobox/boot/drm_file.c').read_text()
a=s.index('static int scalar_atomic_property(');b=s.index('\nint kobox_linux_drm_plane_resources(',a)
Path(sys.argv[1],'property_visibility_actual.inc').write_text(s[a:b])
PY
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 -I"$out" tests/kobox_drm_property_visibility_unit.c -o "$out/unit"
"$out/unit"
