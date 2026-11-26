#!/usr/bin/env python3
"""Reject SIMD/x87 in the whole kernel image, including indirect callees.

The only exceptions are explicit state transfer/initialization instructions at
reviewed boundaries. No function body is exempt. This stronger image-wide rule
avoids pretending that an unresolved indirect edge has no reachable code.
"""
import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path
from check_kernel_cpu_identity_codegen import parse_disassembly

BOUNDARIES = {
    'restoreCurrentThreadXState': {'xrstor64'},
    'saveCurrentThreadXState': {'xsave64', 'xsaveopt64'},
    'smp.enterUserModeFromIdle': {'xrstor64'},
    'arch.x86_64.platform.enableAvxXStateForCurrentCpu': {'fninit'},
    'xstate_runtime.initXStateSupport': {'xsave64'},
    'arch.x86_64.platform.validateUserXState': {'fxsave64'},
    **{name: {'fxsave64', 'fxrstor64'} for name in (
        'deviceInterruptHandlerStub', 'schedulerWakeIpiHandlerStub',
        'timerInterruptHandlerStub')},
}
ROOTS = ('syscallDirectIpcEntry', 'syscallDirectIpcPrepare', 'syscallDirectIpcCommit', 'syscallEntryCommon', 'syscallIpcScalarDispatch', 'finishIpcLive',
         'saveCurrentThreadXState', 'restoreCurrentThreadXState')

# Optimizing for speed inlines the explicit state boundary into its owner.
# A function-name exception alone would admit an unrelated state access there;
# require the complete reviewed DWARF chain at that exact instruction instead.
INLINE_BOUNDARIES = {
    ('boot.entry.enterUserModeIretq', 'xrstor64'): (
        'arch.x86_64.platform.restoreXState',
        'xstate_runtime.restoreCurrentThreadXState', 'boot.entry.enterUserModeIretq'),
    ('smp.apIdleEntry', 'fninit'): (
        'arch.x86_64.platform.enableAvxXStateForCurrentCpu', 'smp.apIdleEntry'),
    ('xstate_runtime.initXStateSupport', 'fninit'): (
        'arch.x86_64.platform.enableAvxXStateForCurrentCpu',
        'xstate_runtime.initXStateSupport'),
    ('finishIpcLive', 'xrstor64'): (
        'arch.x86_64.platform.restoreXState',
        'xstate_runtime.restoreCurrentThreadXState',
        'xstate_runtime.finishIpcLive', 'traps.finishIpcLive'),
}

def read_inline_chains(elf, addresses):
    if not addresses:
        return {}
    text = subprocess.check_output(
        ['addr2line', '-afi', '-e', str(elf), *map(hex, sorted(addresses))], text=True)
    chains, current, function_line = {}, None, False
    for line in text.splitlines():
        if re.fullmatch(r'0x[0-9a-fA-F]+', line):
            current, function_line = int(line, 16), True
            chains[current] = []
        elif current is not None:
            if function_line:
                chains[current].append(line)
            function_line = not function_line
    return {pc: tuple(chain) for pc, chain in chains.items()}

def audit(bodies, names, roots=ROOTS, inline_chains=None):
    inline_chains = inline_chains or {}
    errors = [f'missing root: {name}' for name in roots if name not in names]
    boundaries = []
    for name, start in names.items():
        for pc, op, args in bodies[start]:
            if re.search(r'%(?:[xyzt]mm\d+|mm\d+|st(?:\(\d+\))?|k[0-7]|bnd\d+)\b', args):
                errors.append(f'{name}+{pc-start:x}: SIMD register: {op} {args}')
            elif (op.startswith(('f', 'v', 'xsave', 'xrstor', 'tile', 'bnd')) or
                  op in ('ldmxcsr', 'stmxcsr', 'emms', 'ldtilecfg', 'sttilecfg')):
                expected = INLINE_BOUNDARIES.get((name, op))
                reviewed_inline = expected is not None and inline_chains.get(pc) == expected
                if op not in BOUNDARIES.get(name, set()) and not reviewed_inline:
                    errors.append(f'{name}+{pc-start:x}: non-scalar instruction: {op} {args}')
                else:
                    boundaries.append(dict(function=name, address=hex(pc), opcode=op))
    return errors, boundaries

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('elf', type=Path)
    p.add_argument('--output', type=Path)
    a = p.parse_args()
    b, n = parse_disassembly(subprocess.check_output(
        ['objdump', '-d', '--no-show-raw-insn', str(a.elf)], text=True))
    candidates = {pc for name, start in n.items() for pc, op, _ in b[start]
                  if (name, op) in INLINE_BOUNDARIES}
    chains = read_inline_chains(a.elf, candidates)
    errors, boundaries = audit(b, n, inline_chains=chains)
    report = dict(sha256=hashlib.sha256(a.elf.read_bytes()).hexdigest(),
                  bodies=len(b), instructions=sum(map(len,b.values())),
                  errors=errors, state_boundaries=boundaries,
                  inline_chains={hex(pc): chain for pc, chain in chains.items()},
                  scope='whole linked kernel, including IRQ/exception and indirect callees')
    if a.output: a.output.write_text(json.dumps(report, indent=2)+'\n')
    if errors: raise SystemExit('\n'.join(errors))
    print(f'Kernel scalar codegen: {len(b)} bodies, SIMD/x87 arithmetic=0 PASS')
if __name__ == '__main__': main()
