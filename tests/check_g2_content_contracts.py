#!/usr/bin/env python3
"""G2 scoped lock/boot tripwires. Not an SMP or Zig lifetime proof."""
from pathlib import Path
import re
from check_kernel_address_boundaries import code_only, function_body
ROOT = Path(__file__).resolve().parents[1]


def check(root):
    read = lambda name: code_only((root / name).read_text())
    errors = []
    entry = read('kernel/src/boot/entry.zig')
    boundary = function_body(entry, 'assertBootConstructionBoundary')
    if any(s not in boundary for s in (
        'assertRootEmpty()', '.permits(smp.currentCpuSlotIfKnown(), kernel_runtime.kernel_state_ready, scheduler.apUserDispatchReady())',
        'assertKernelStateWakeDeferralEnded()')):
        errors.append('G2 boot construction exclusion bypassed')
    if '@import("construction_boundary.zig").permits' not in function_body((root / 'kernel/src/boot/entry.zig').read_text(), 'assertBootConstructionBoundary'):
        errors.append('G2 boot boundary must use the tested predicate')
    guard = function_body(read('kernel/src/boot/construction_boundary.zig'), 'permits')
    if 'return cpu == 0 and !state_ready and !user_dispatch;' not in guard:
        errors.append('G2 boot exclusion must reject unknown/AP CPU, ready and dispatch')
    construct = function_body(entry, 'constructBootProcesses')
    order = ('assertBootConstructionBoundary();', 'syscalls.lockKernelStateForBoot();',
             'checkHighRam(state, init_principal)', 'syscalls.unlockKernelStateForBoot();',
             'assertBootConstructionBoundary();')
    cursor = 0
    for token in order:
        where = construct.find(token, cursor)
        if where < 0:
            errors.append('G2 boot COW construction boundary order changed')
            break
        cursor = where + len(token)
    high = construct.find('checkHighRam(state, init_principal)')
    for token in ('@atomicStore(bool, &kernel_runtime.kernel_state_ready, true', 'scheduler.enableApUserDispatch()'):
        if construct.find(token) <= high:
            errors.append('G2 boot plan can run after state/dispatch publication')
    high_body = function_body(entry, 'checkHighRam')
    tokens = ('state.prepareNativeVmaCowMapping(', 'kernel.KernelState.copyPhysicalPage(copy, plan.source_paddr)', 'state.commitNativeVmaCowMapping(')
    positions = [high_body.find(t) for t in tokens]
    if -1 in positions or positions != sorted(positions):
        errors.append('G2 boot direct prepare/copy/commit exclusion changed')
    if len(re.findall(r'\bcheckHighRam\s*\(', entry)) != 2:
        errors.append('G2 boot plan caller census changed')
    copy = read('kernel/src/user_copy.zig')
    for name in ('resolveNativeVmaCowMappingWithAddressSpaceLocked', 'resolveNativeVmaFaultMappingWithAddressSpaceLocked'):
        body = function_body(copy, name)
        if ('captureFaultAddressSpaceHold(principal)' not in body or 'defer address_space_hold.assertCurrent();' not in body or
                'unlockAddressSpace(' in body or 'unlockVmTransaction(' in body):
            errors.append('G2 runtime fault plan must retain its original A hold: ' + name)
    cow = function_body(copy, 'resolveNativeVmaCowMappingWithAddressSpaceLocked')
    tokens = ('if (!state.nativeVmaCowPlanSourceIsCurrent(principal, plan))',
              'kernel.KernelState.copyPhysicalPage(candidate, plan.source_paddr)',
              'state.commitNativeVmaCowMapping(principal, plan, candidate, free_list)')
    positions = [cow.find(t) for t in tokens]
    if -1 in positions or positions != sorted(positions):
        errors.append('G2 source must be revalidated before copy and commit')
    if positions[0] >= 0:
        region = cow[cow.rfind('const mapping = blk:', 0, positions[0]):positions[-1]]
        if ('user_vm.lockSharedVmObjects();' not in region or
                'defer user_vm.unlockSharedVmObjects();' not in region or
                region.count('user_vm.unlockSharedVmObjects();') != 1 or
                'address_space_hold.assertCurrent();' not in region):
            errors.append('G2 raw source copy escaped its continuous V and A hold')
    return errors


if __name__ == '__main__':
    errors = check(ROOT)
    if errors:
        raise SystemExit('\n'.join(errors))
    print('G2 content contracts: runtime A continuity, V revalidate/copy/commit, explicit boot exclusion PASS')
