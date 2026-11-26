#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=.artifacts/tests/lpr-poll-dispatch
mkdir -p "$out"
python3 - <<'PY'
from pathlib import Path
s=Path('userland/personality/linux/runtime/lpr_socket.c').read_text()
a=s.index('struct lpr_pipe_poll_batch {');b=s.index('static int64_t lpr_linux_poll_wait(',a)
f=s.index('typedef struct lpr_linux_pollfd {');g=s.index('} lpr_linux_pollfd_t;',f)+len('} lpr_linux_pollfd_t;')
macros='\n'.join(l for l in s.splitlines() if l.startswith('#define LPR_LINUX_POLL'))
Path('.artifacts/tests/lpr-poll-dispatch/actual.inc').write_text(macros+'\n'+s[f:g]+'\n'+s[a:b])
PY
includes=(-Iuserland -Imusl/pachaos/include -Ikobox2/protocol/include -Ikobox2/protocol/generated/include -I"$out")
for module in libipc libpacha personality filed termd gpud inputd netd unixd lpr_supervisor; do includes+=("-Iuserland/$module/include"); done
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 -ffunction-sections -fdata-sections "${includes[@]}" tests/lpr_poll_dispatch_unit.c \
 -Wl,--gc-sections -o "$out/unit"
"$out/unit"
