#!/usr/bin/env python3
"""Keep ordinary writes usable by LPR's 16 KiB async fault/signal stack."""
from pathlib import Path
import re
import subprocess
import sys

runtime = Path(sys.argv[1] if len(sys.argv) > 1 else '.artifacts/lpr/default.so')
assembly = subprocess.check_output(
    ['objdump', '-d', '--disassemble=lpr_backend_write', str(runtime)], text=True)
if '<lpr_backend_write>:' not in assembly:
    raise SystemExit('missing lpr_backend_write symbol')
# Conservative bound: sum every explicit stack reservation, including pushes
# in mutually exclusive branches. Leave room for the rest of fault reporting.
reserved = sum(int(n, 16) for n in re.findall(r'sub\s+\$0x([0-9a-f]+),%rsp', assembly))
reserved += 8 * len(re.findall(r'\bpush\s', assembly))
if reserved > 4096:
    raise SystemExit(f'ordinary write stack budget exceeded: {reserved} > 4096 bytes')
print(f'LPR ordinary write stack: {reserved} <= 4096 bytes PASS')
