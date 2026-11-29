#!/usr/bin/env bash
set -euo pipefail
ulimit -c 0
cd "$(dirname "$0")/.."
out=.artifacts/tests/kobox-drm-i915-exec
mkdir -p "$out"
python3 - "$out" <<'PY'
from pathlib import Path
import sys
source=Path('kobox2/linux-sandbox/kobox/boot/drm_file.c').read_text()
functions=[]
for signature in ('static bool valid_context(', 'static int check_owner(',
                  'static int private_ioctl(', 'static void i915_prepare_exec_backing(',
                  'int kobox_linux_drm_i915_execbuffer('):
 start=source.index(signature);brace=source.index('{',start);depth=1;end=brace+1
 while depth:
  depth+=(source[end]=='{')-(source[end]=='}');end+=1
 functions.append(source[start:end])
Path(sys.argv[1],'drm_i915_exec_actual.inc').write_text('\n\n'.join(functions)+'\n')
PY
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fno-omit-frame-pointer \
 -fsanitize=address,undefined -D__EXPORTED_HEADERS__ -D__user= \
 -I "$out" -I kobox2/linux-sandbox/include/uapi \
 -I kobox2/protocol/include -I kobox2/protocol/generated/include \
 tests/kobox_drm_i915_exec_unit.c -o "$out/unit"
"$out/unit"
