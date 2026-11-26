#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=.artifacts/tests/lpr-drm-forward
mkdir -p "$out"
python3 - "$out" <<'PY'
from pathlib import Path
import sys
s=Path('userland/personality/linux/runtime/lpr_fd/ops.c').read_text()
def function(signature):
 a=s.index(signature);b=s.index('{',a);n=1;e=b+1
 while n:
  n+=(s[e]=='{')-(s[e]=='}');e+=1
 return s[a:e]
a=s.index('    if (pin->ops_id == LPR_FD_OPS_INPUT) {');b=s.index('    if (pin->ops_id == LPR_FD_OPS_DMABUF)',a)
text=function('static pacha_fd_t lpr_transfer_duplicate_capability(')+'\n'+function('static int64_t lpr_ops_drm_close(')+'\n'+function('static int64_t lpr_ops_input_close(')+'\n'
text+='''static int prepare(const lpr_fd_pin_t *pin,struct unix_transfer_item *item,
 pacha_fd_t *capability_fds,uint32_t capability_capacity,uint32_t *out_capability_count) {
 memset(item,0,sizeof(*item));*out_capability_count=0;
 item->provider=pin->ops_id;item->rights=pin->effective_rights;
'''+s[a:b]+'return -LPR_LINUX_EOPNOTSUPP;\n}\n'
Path(sys.argv[1],'drm_forward_actual.inc').write_text(text)
PY
includes=()
for module in libipc libpacha personality daemons/common filed termd gpud inputd netd unixd lpr_supervisor; do
 includes+=("-Iuserland/$module/include")
done
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 "${includes[@]}" -Iuserland -Imusl/pachaos/include -Ikobox2/protocol/include \
 -Ikobox2/protocol/generated/include -I"$out" tests/lpr_drm_forward_unit.c -o "$out/unit"
"$out/unit"
