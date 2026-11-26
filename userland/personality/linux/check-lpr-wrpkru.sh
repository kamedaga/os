#!/usr/bin/env bash
set -euo pipefail

# Usage: check-lpr-wrpkru.sh LPR_SO ISOLATED
# ISOLATION.md "Gates": the only WRPKRU (0F 01 EF) bytes in the image may be
# the gates, each `mov $V,%eax; wrpkru; cmp $V,%eax; jne
# lpr_isolation_violation`, plus the one in lpr_isolation_violation itself,
# which only exits. Any other occurrence, in any segment and at any byte
# offset, is a place where a guest jump could open the runtime's key. An
# unisolated image must contain none.
image="${1:?usage: check-lpr-wrpkru.sh LPR_SO ISOLATED}"
isolated="${2:?usage: check-lpr-wrpkru.sh LPR_SO ISOLATED}"

readelf_bin="${READELF:-}"
if [[ -z "$readelf_bin" ]]; then
  if command -v llvm-readelf >/dev/null 2>&1; then
    readelf_bin="llvm-readelf"
  else
    readelf_bin="readelf"
  fi
fi

violation=0
exec_delta=0
if [[ "$isolated" == 1 ]]; then
  violation="$("$readelf_bin" -sW "$image" | awk '$8 == "lpr_isolation_violation" && !found { print $2; found = 1 }')"
  if [[ -z "$violation" ]]; then
    echo "LPR WRPKRU check: no lpr_isolation_violation in $image" >&2
    exit 1
  fi
  # vaddr - file offset of the executable LOAD segment.
  exec_delta="$("$readelf_bin" -lW "$image" | awk '$1 == "LOAD" && ($7 ~ /E/ || $8 ~ /E/) && !found { printf "%d", strtonum($3) - strtonum($2); found = 1 }')"
fi

od -An -v -tx1 "$image" | tr -s ' ' '\n' | awk -v isolated="$isolated" \
  -v violation="$((16#${violation#0x}))" -v delta="$exec_delta" '
  NF { b[n++] = $1 }
  function u8(i) { return strtonum("0x" b[i]) }
  function rel32(i,   v) {
    v = u8(i) + u8(i + 1) * 256 + u8(i + 2) * 65536 + u8(i + 3) * 16777216
    return v >= 2147483648 ? v - 4294967296 : v
  }
  END {
    hits = 0; bad = 0
    for (i = 0; i + 2 < n; i++) {
      if (b[i] != "0f" || b[i + 1] != "01" || b[i + 2] != "ef") continue
      hits++
      ok = 0
      if (isolated == 1) {
        # The violation path: xor %eax,%eax; wrpkru at symbol + 6.
        if (i + delta == violation + 6 && b[i - 2] == "31" && b[i - 1] == "c0") ok = 1
        # A gate: b8 V 00 00 00 | 0f 01 ef | 83 f8 V | 0f 85 rel32.
        if (i >= 5 && b[i - 5] == "b8" && b[i - 3] == "00" && b[i - 2] == "00" &&
            b[i - 1] == "00" && b[i + 3] == "83" && b[i + 4] == "f8" &&
            b[i + 5] == b[i - 4] && b[i + 6] == "0f" && b[i + 7] == "85" &&
            i + 12 + rel32(i + 8) + delta == violation) ok = 1
      }
      if (!ok) {
        printf("LPR WRPKRU outside a gate at file offset 0x%x\n", i) > "/dev/stderr"
        bad = 1
      }
    }
    if (isolated == 1 && hits == 0) {
      print "LPR WRPKRU check: isolated image without gates" > "/dev/stderr"
      bad = 1
    }
    exit bad
  }
'
