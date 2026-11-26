#!/usr/bin/env python3
"""Keep S3 public admission separate from canonical VMA authority."""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]


def body(source, name):
    match = re.search(r'\bfn ' + name + r'\(', source)
    assert match, name
    start = source.index('{', match.end())
    depth = 1
    end = start + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start + 1:end - 1]


def check(runtime, copy, boot):
    wait = body(runtime, 'futexWaitMode')
    compound = body(runtime, 'futexWakeWaitMode')
    for text, va in ((wait, 'user_va'), (compound, 'wait_va')):
        assert f'if (mode == .private_only) privateFutexKey(proc, {va}) else resolveFutexLocked' in text, 'private WAIT must bypass resolver'
        assert 'readFutexWaitWordLocked' in text
        for forbidden in ('vmaEntry', 'lockSharedVmObjects', 'lookupUserFutexPage'):
            assert forbidden not in text, 'private admission adds lookup/lock: ' + forbidden
    assert wait.count('resolveFutexLocked(') == 1
    assert compound.count('resolveFutexLocked(') == 2
    # This guard must precede A acquisition as well as read/comparison.
    guard = 'if (mode == .private_only and scheduler.futexPiHasAddress(proc, user_va))'
    assert wait.index(guard) < wait.index('lockFutexUserAddressSpace(') < wait.index('readFutexWaitWordLocked(') < wait.index('if (current != expected)')
    assert compound.index('scheduler.futexPiHasAddress(proc, wait_va)') < compound.index('if (!address_locked) address_locked = lockFutexUserAddressSpace')
    op = body(runtime, 'futexWakeOpMode')
    private = body(op.replace('if (mode == .private_only)', 'fn privateBranch()'), 'privateBranch')
    canonical = body(op.replace('if (mode == .vma)', 'fn canonicalBranch()'), 'canonicalBranch')
    assert 'privateFutexKey(proc, first)' in private and 'privateFutexKey(proc, second)' in private
    assert 'futexKeyHasPi(first_key) or futexKeyHasPi(second_key)' in private
    assert 'resolveFutexLocked' not in private
    assert op.index('if (mode == .private_only)') < op.index('lockFutexUserAddressSpace(') < op.index('atomic(proc, second, operation, operand)')
    assert op.count('resolveFutexLocked(') == canonical.count('resolveFutexLocked(') == 2
    assert 'return futexWakeOpMode(wake, h, proc, frame, .private_only);' in body(runtime, 'futexWakeOpWithWake')
    for field, target in (
        ('resident_read_user_u32_with_address_space_locked', 'readUserU32ResidentWithAddressSpaceLocked'),
        ('resident_read_futex_vma_u32_with_address_space_locked', 'readFutexVmaU32ResidentWithAddressSpaceLocked'),
    ):
        assert re.findall(r'\.' + field + r'\s*=\s*user_copy\.(\w+)', boot) == [target], 'boot reader wiring: ' + field
    selector = body(runtime, 'readFutexWaitWordLocked')
    assert 'if (mode == .private_only) return readUserU32UnderFutexAndAddressSpaceLocks(h, proc, va);' in selector
    private_read = body(copy, 'readUserU32ResidentWithAddressSpaceLocked')
    for forbidden in ('ramCachePolicyForLockedPage', 'lookupUserFutexPage', 'vmaEntry', 'lockSharedVmObjects'):
        assert forbidden not in private_read, 'private reader admission narrowed: ' + forbidden
    assert 'lookupUserPhysicalPageWithAddressSpaceLocked' in private_read
    assert '@atomicLoad(u32, word, .acquire)' in private_read
    canonical = body(copy, 'readFutexVmaU32ResidentWithAddressSpaceLocked')
    assert 'lookupUserFutexPageWithAddressSpaceLocked' in canonical and '!= .ordinary' in canonical
    clear = body(runtime, 'clearTidAndWake')
    assert clear.index('copy_bytes_to_user_va') < clear.index('futexWake(')
    for forbidden in ('resolveFutexLocked', 'futexKeyHasPi', 'resident_atomic'):
        assert forbidden not in clear, 'public zero must use fault-capable copyout'
    internal = body(runtime, 'clearTidAndWakeMode')
    assert internal.index('populate(proc, user_va, 4, true)') < internal.index('futex_waiters_lock.lock()')


runtime = (ROOT / 'kernel/src/syscall/runtime.zig').read_text()
copy = (ROOT / 'kernel/src/user_copy.zig').read_text()
boot = (ROOT / 'kernel/src/boot/entry.zig').read_text()
check(runtime, copy, boot)
# Independent static negative controls; runtime mutations are also executed.
for old, new, which in (
    ('if (mode == .private_only) privateFutexKey(proc, user_va) else resolveFutexLocked', 'resolveFutexLocked', 'runtime'),
    ('    const window = PhysCopyWindowGuard.lock();', '    if (ramCachePolicyForLockedPage(paddr.toInt()) != .ordinary) return null;\n    const window = PhysCopyWindowGuard.lock();', 'reader'),
):
    try:
        if which == 'runtime':
            check(runtime.replace(old, new, 1), copy, boot)
        else:
            start = copy.index('pub fn readUserU32ResidentWithAddressSpaceLocked')
            check(runtime, copy[:start] + copy[start:].replace(old, new, 1), boot)
    except AssertionError:
        continue
    raise AssertionError('static negative control escaped: ' + which)
# Guard and boot pointer controls exercise the same checker entry as the gate.
for name, changed_runtime, changed_boot in (
    ('WAKE_OP resolver', runtime.replace('first_key = privateFutexKey(proc, first);', 'first_key = resolveFutexLocked(h, proc, first, mode, .key_only) catch return 0 -% sc.syscall_err_map;', 1), boot),
    ('WAIT PI late', runtime.replace('if (mode == .private_only and scheduler.futexPiHasAddress(proc, user_va))', 'if (false)', 1), boot),
    ('boot readers swapped', runtime, boot.replace('user_copy.readUserU32ResidentWithAddressSpaceLocked', 'user_copy.TEMP').replace('user_copy.readFutexVmaU32ResidentWithAddressSpaceLocked', 'user_copy.readUserU32ResidentWithAddressSpaceLocked').replace('user_copy.TEMP', 'user_copy.readFutexVmaU32ResidentWithAddressSpaceLocked')),
):
    try:
        check(changed_runtime, copy, changed_boot)
    except (AssertionError, ValueError):
        continue
    raise AssertionError('static negative control escaped: ' + name)
print('futex private admission: static contract and 5 negative controls passed')
