#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=.artifacts/tests/lpr-socket-poll-lifetime
mkdir -p "$out"
python3 - <<'PY'
from pathlib import Path
s=Path('userland/personality/linux/runtime/lpr_socket.c').read_text()
a=s.index('static int64_t lpr_linux_socket_poll_one(');b=s.index('static int64_t lpr_linux_socket_wait_events_until(',a)
macros='\n'.join(l for l in s.splitlines() if l.startswith('#define LPR_LINUX_POLL'))
Path('.artifacts/tests/lpr-socket-poll-lifetime/actual.inc').write_text(macros+'\n'+s[a:b])
PY
includes=(-Iuserland -Imusl/pachaos/include -Ikobox2/protocol/include -Ikobox2/protocol/generated/include -I"$out")
for module in libipc libpacha personality filed termd gpud inputd netd unixd lpr_supervisor; do includes+=("-Iuserland/$module/include"); done
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 -ffunction-sections -fdata-sections "${includes[@]}" tests/lpr_socket_poll_lifetime_unit.c \
 -Wl,--gc-sections -o "$out/unit"
"$out/unit"
