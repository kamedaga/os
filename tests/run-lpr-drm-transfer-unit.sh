#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=.artifacts/tests/lpr-drm-transfer
mkdir -p "$out"
python3 - "$out" "${LPR_DRM_TRANSFER_SOURCE:-userland/personality/linux/runtime/lpr_fd/ops.c}" <<'PY'
from pathlib import Path
import sys
s=Path(sys.argv[2]).read_text()
def block(start):
 b=s.index('{',start); n=1; e=b+1
 while n:
  n+=(s[e]=='{')-(s[e]=='}');e+=1
 return s[b+1:e-1],e
def function(sig):
 a=s.index(sig);_,e=block(a);return s[a:e]
export,_=block(s.index('if (pin->ops_id == LPR_FD_OPS_DRM) {'))
validation,_=block(s.index('} else if (item->provider == LPR_FD_OPS_DRM) {'))
assignment,_=block(s.index('} else {\n            lpr_drm_backend_t *drm = states[prepared_count];'))
a=s.index('        if (item->object == 0');b=s.index('        const pacha_fd_t *item_capabilities',a)
preamble=s[a:b]
output=function('static pacha_fd_t lpr_transfer_duplicate_capability(')+'\n'
output+='''static int prepare(const lpr_fd_pin_t *pin, struct unix_transfer_item *item,
 pacha_fd_t *capability_fds,uint32_t capability_capacity,uint32_t *out_capability_count) {
 memset(item,0,sizeof(*item)); *out_capability_count=0;
 item->provider=pin->ops_id;item->rights=pin->effective_rights;
'''+export+'}\n'
output+='''static int stage(const struct unix_transfer_item *item,const pacha_fd_t *capability_fds,
 lpr_drm_backend_t *out) {
 int status=0; unsigned next_capability=0,capability_count=2,prepared_count=0;
 uint64_t known_rights=UINT64_MAX; void *states[1]={out};
 do {\n'''+preamble+'''const pacha_fd_t *item_capabilities=capability_fds;
'''+validation+'''if(status)break;
 uint64_t handle=item->object,linux_flags=item->flags;
'''+assignment+'''}while(0);return status;
}\n'''
Path(sys.argv[1],'drm_transfer_actual.inc').write_text(output)
PY
includes=()
for module in libipc libpacha personality daemons/common filed termd gpud inputd netd unixd lpr_supervisor; do
 includes+=("-Iuserland/$module/include")
done
clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 "${includes[@]}" -Iuserland -Imusl/pachaos/include -Ikobox2/protocol/include \
 -Ikobox2/protocol/generated/include -I"$out" tests/lpr_drm_transfer_unit.c -o "$out/unit"
"$out/unit"
