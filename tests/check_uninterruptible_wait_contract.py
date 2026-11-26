#!/usr/bin/env python3
"""uninterruptible wait ABI and actual caller boundaries; negative cases must fail this check."""
import re
from pathlib import Path
from check_kernel_storage_boundaries import function_body, production_source
ROOT = Path(__file__).resolve().parents[1]
SCHED = 'kernel/src/scheduler_connection.zig'
RUNTIME = 'userland/personality/linux/runtime/'

def c_function_body(text, name):
    match = re.search(r'\b'+re.escape(name)+r'\s*\([^;{]*\)\s*\{', text)
    if not match:
        raise ValueError('missing C function '+name)
    start = match.end(); depth = 1
    for end in range(start, len(text)):
        depth += (text[end] == '{') - (text[end] == '}')
        if not depth:
            return text[start:end]
    raise ValueError('unclosed C function '+name)

def source_files():
    paths = [SCHED, 'kernel/src/clockevent.zig', 'kernel/src/traps.zig', 'kernel/src/syscall/process.zig', 'kernel/src/syscall/runtime.zig',
             'kernel/src/syscall/fd.zig', 'kernel/src/syscall/native_ipc.zig',
             'kernel/abi/runtime_abi.zig', 'kernel/abi/fd_abi.zig', 'kernel/abi/ipc_abi.zig',
             'userland/libpacha/include/pacha/abi.h', 'musl/pachaos/include/pachaos/abi.h',
             'musl/pachaos/syscall/native_raw.h']
    paths += [str(p.relative_to(ROOT)) for p in (ROOT/RUNTIME).rglob('*.c')]
    paths += [RUNTIME+'support/native_wait.h']
    # All project-owned native callers, including test/bench and libc shims.
    for directory in ['userland','tests','musl/pachaos']:
        paths += [str(p.relative_to(ROOT)) for p in (ROOT/directory).rglob('*') if p.suffix in ['.c','.h']]
    paths += [str(p.relative_to(ROOT)) for p in (ROOT/'kernel/src').rglob('*.zig')]
    return {p:(ROOT/p).read_text() for p in paths}

def check(files):
    errors=[]
    def require(ok,why):
        if not ok: errors.append(why)
    s=production_source(files[SCHED])
    require('signal_interrupt_consumed' not in s,'consumed exception remains')
    for name,flag in [('blockCurrentThreadPreferred','wait_uninterruptible'),('parkApThreadForBlockPreferred','wait_uninterruptible'),('tryWakeWaitTransferLocked','request.wait_uninterruptible')]:
        b=function_body(s,name)
        ctx='source_ctx' if name=='tryWakeWaitTransferLocked' else 'ctx'
        pattern=(r'firstUnblockedPendingSignal\('+ctx+r'\) != 0 and '
                 +ctx+r'\.signal_entry != 0 and '+ctx+r'\.signal_delivery_ready and\s*!'
                 +re.escape(flag))
        require(bool(re.search(pattern,b)),name+' admission')
        # The rejecting branch may unlock, but the accepted path from saved
        # frame capture through blocked publication may not release T.
        start=b.find('var saved = frame.*;');end=b.find('verifiedBlockThread(current_thread);',start)
        if name=='tryWakeWaitTransferLocked':end=b.find('source.ownership = .blocked;',start)
        require(start>=0 and end>start and 'thread_table.unlock' not in b[start:end],name+' atomic block')
    for name in ['blockCurrentThread', 'parkApThreadForBlock']:
        b=function_body(s,name)
        require('return '+name+'Preferred(frame, wait_mailbox, wait_uninterruptible, wait_token, deadline, resume_rax, before_block, null);' in b, name+' forwards admission')
    # Park receives an already converted deadline. Reading the clock under T
    # would extend relative waits on retry and mix ABI durations with ns keys.
    for name in ['blockCurrentThreadPreferred', 'parkApThreadForBlockPreferred', 'tryWakeWaitTransferLocked']:
        b=function_body(s,name)
        require('waitStartNs(' not in b and 'waitDeadlineAfter' not in b, name+' precomputed ns deadline')
        require('.encoded()' in b, name+' typed deadline storage')
    require('wake_tick' not in s, 'legacy thread tick representation')
    require('wake_deadline_ns: u64 = no_deadline' in s, 'explicit no-deadline encoding')
    require('pub const WaitDeadline = union(enum)' in s, 'deadline type must distinguish ABI durations')
    require('now_ns < ctx.wake_deadline_ns' in function_body(s,'wakeIfTimerExpiredLocked'), 'ns expiry comparison')
    require('(lapic_tick_count +| 1) *| 1_000_000' in function_body(s,'waitStartNs'), 'tick-only start upper bound')
    for name in ['blockCurrentThreadPreferred', 'parkApThreadForBlockPreferred']:
        b=function_body(s,name)
        require('now_ns' not in b, name+' past deadlines follow ordinary registration')
    require(s.count('tree.insert(&ctx.deadline_node') == 2 and s.count('tree.remove(&ctx.deadline_node') == 2, 'deadline index mutations confined to setter and reconcile')
    for name in ['setWakeDeadlineLocked', 'reconcileDeadlineLocked']:
        b=function_body(s,name)
        require('tree.insert(&ctx.deadline_node' in b and 'tree.remove(&ctx.deadline_node' in b, name+' owns index mutation')
    traps=files['kernel/src/traps.zig']
    require('scheduler.wakeExpiredTimers(now_ns orelse scheduler.lapic_tick_count *| 1_000_000);' in traps, 'IRQ ns snapshot passed to thread expiry')
    timer=function_body(traps,'timerInterruptDispatch')
    gate=timer.find('if (!tick_elapsed)')
    require(0 <= timer.find('scheduler.wakeExpiredTimers(') < gate, 'S4 thread delivery before tick gate')
    for call in ['completeProcessSignalTimersFromInterrupt(', 'completePendingIrqFdWaitersFromInterrupt(', 'retryPendingThreadMaintenance(', 'preemptBootstrapThread(']:
        require(timer.find(call) > gate, 'S4 tick maintenance remains gated: '+call)
    require(timer.count('scheduler.wakeExpiredTimers(') == 1, 'S4 one expiry pass per IRQ')
    table=s[s.index('const ThreadTableState = struct'):s.index('fn threadDirectory')]
    unlock=function_body(table,'unlock')
    require(s.count('clockevent.publishThread(') == 1 and unlock.count('clockevent.publishThread(first)') == 1, 'S4 unlock sole T publisher')
    publishers = [p for p,t in files.items() if p.startswith('kernel/src/') and re.search(r'\.publishThread\s*\(', production_source(t))]
    require(publishers == [SCHED], 'S4 no publisher in another kernel module')
    publication_mentions = sum(len(re.findall(r'\bpublishThread\s*\(', production_source(t))) for p,t in files.items() if p.startswith('kernel/src/'))
    require(publication_mentions == 2, 'S4 exactly one publication call plus its declaration')
    require(s.count('clockevent.notifyThreadEarlier(') == 1 and unlock.count('if (earlier) clockevent.notifyThreadEarlier()') == 1, 'S4 unlock sole earlier notifier')
    require(unlock.find('clockevent.publishThread(first)') < unlock.find('self.lock_state.unlockKeepingInterruptsDisabled()') < unlock.find('clockevent.notifyThreadEarlier()'), 'S4 publish locked notify unlocked')
    require('const earlier = clockevent.deadlineBecameEarlier(self.published_first, first)' in unlock, 'S4 capture earlier under T')
    require('const restore_interrupts = self.lock_state.unlockKeepingInterruptsDisabled()' in unlock and unlock.find('enableInterruptsForSchedulerLock()') > unlock.find('clockevent.notifyThreadEarlier()'), 'S4 notify with IF clear')
    expiry=function_body(s,'wakeExpiredTimers')
    require('thread_table.lock()' in expiry and 'tryLock' not in expiry and 'try_once' not in expiry, 'S4 blocking T in IRQ')
    require('processed == 64' in expiry and 'remaining or publish_failed' in expiry, 'S4 batch bound and failure retry')
    ce=production_source(files['kernel/src/clockevent.zig'])
    require('@atomicStore(u64, &thread_deadline_ns, deadline, .release)' in function_body(ce,'publishThread'), 'S4 release publication')
    require('@atomicLoad(u64, &thread_deadline_ns, .acquire)' in function_body(ce,'publishedThreadDeadline'), 'S4 acquire consumption')
    require('contention_retry_ns' not in function_body(ce,'notifyThreadEarlier'), 'S4 T notify preserves K retry')
    require('now_ns +| 50_000 else 0' in function_body(ce,'finishThreadDelivery'), 'S4 bounded retry clears on completion')
    require('@max(deadline, now_ns +| 10_000)' in ce and 'programmed_deadline_ns = deadline' in ce, 'S4 arm floor logical cache')
    require('var cursor = timer_cursor;' in expiry and 'timer_cursor = node.key;' in expiry, 'F2 persistent scalar cursor')
    require('wrapped' in expiry and 'deadline_index.Key.less(start.?, candidate.?.key)' in expiry, 'F2 single wrap boundary')
    require('deadline <= physical_arm_ns and target >= physical_arm_ns' in ce, 'F1 preserve physical arm')
    require('pending_tick_ns = now_ns +|' in ce and '@min(pending_tick_ns, selectDeadlines' in ce, 'F1 preserve unconsumed tick')
    require('clock.monotonicSourceReady() and lapic.highResolutionReady()' in ce, 'F3 both boot capabilities')
    require('if (!Transport.capable()) return;' in function_body(ce,'notifyThreadWith'), 'F3 gate T transport')
    require('activateThreadDeadlines();' in files['kernel/src/boot/entry.zig'], 'F3 boot activation rereads slot')
    rt=files['kernel/src/syscall/runtime.zig']
    b=function_body(rt,'nanosleep')
    require('waitDeadlineAfterNs(duration_ns)' in b, 'nanosleep direct ns duration')
    b=function_body(rt,'futexPi')
    require(b.count('waitDeadlineFromPiMs(')==1 and b.find('waitDeadlineFromPiMs(')<b.find('while (true)'), 'PI absolute conversion once outside retry')
    require('var remaining' not in b and 'deadline_ms' not in b, 'PI must not rebuild a relative deadline')
    b=function_body(s,'deliverSignalLocked')
    require('!ctx.wait_uninterruptible' in b,'signal U admission')
    for name in ['wakeIfTimerExpiredLocked','wakeIfWaitingTokenGenerationLocked','publishClaimedWaitLocked','cancelCurrentWaitToken','installExecContextForCurrentThread']:
        b=function_body(s,name)
        require('ctx.wait_uninterruptible = false;' in b,name+' retires attribute')
    for name in ['wakeIfTimerExpiredLocked','wakeIfWaitingTokenGenerationLocked']:
        require('ctx.wait_uninterruptible = wait_uninterruptible;' in function_body(s,name),name+' rollback attribute')
    require('wait_uninterruptible' not in files['kernel/src/syscall/process.zig'],'kill must ignore U')
    require('wait_uninterruptible' not in function_body(s,'releaseThreadLocked'),'release must ignore U')
    for p in ['kernel/abi/runtime_abi.zig','kernel/abi/fd_abi.zig','kernel/abi/ipc_abi.zig']:
        require('wait_uninterruptible: u64 = 1 << 1;' in files[p],p+' flag')
    for p in ['userland/libpacha/include/pacha/abi.h','musl/pachaos/include/pachaos/abi.h','musl/pachaos/syscall/native_raw.h']:
        require('WAIT_UNINTERRUPTIBLE (1ull << 1)' in files[p],p+' flag')
    # K3 keeps the old public flag decoder in a private-only adapter; effects
    # and forwarding now live in the common mode frontend checked below.
    # F is the first protected effect in WAIT and WAKE_WAIT. Check that
    # boundary directly so selecting either resident reader cannot hide it.
    for adapter,target in [('futexWait','futexWaitMode'),('futexWakeWaitWithOps','futexWakeWaitMode')]:
        body=function_body(files['kernel/src/syscall/runtime.zig'],adapter)
        require(target+'(' in body and '.private_only' in body, adapter+' legacy private adapter')
        require('futex_waiters_lock.lock' not in body and 'copy_user' not in body, adapter+' adapter has no effects')
    for p,name,abi,access in [('kernel/src/syscall/runtime.zig','futexWaitMode','runtime_abi','readFutexWaitWordLocked'),('kernel/src/syscall/runtime.zig','futexWakeWaitMode','runtime_abi','futex_waiters_lock.lock'),('kernel/src/syscall/fd.zig','fdWaitMany','fd_abi','readPollItems'),('kernel/src/syscall/native_ipc.zig','recvWaitArgs','ipc_abi','readReceive(')]:
        b=function_body(files[p],name)
        require(0<=b.find('flags & ~'+abi+'.wait_uninterruptible')<b.find(access),name+' flags before effects')
        if name in ('futexWaitMode', 'futexWakeWaitMode'):
            for effect in ('futex_waiters_lock.lock', 'readFutexWaitWordLocked'):
                require(0 <= b.find('flags & ~runtime_abi.wait_uninterruptible') < b.find(effect), name+' flags before '+effect)
        if name == 'recvWaitArgs':
            require('switchIpc(h, frame, flags, wait_token, block_deadline, preferred, null)' in b, name+' flag forwarding')
            b = function_body(files[p], 'switchIpc')
        require('(flags & '+abi+'.wait_uninterruptible) != 0' in b,name+' flag forwarding')
    b=function_body(files['kernel/src/syscall/native_ipc.zig'],'notifyWait')
    require(0<=b.find('flags & ~ipc_abi.notify_wait_known_flags')<b.find('notifyPeer('),'notify flags before outbound')
    # Twelve internal classes share these seven futex sites and RPC/session wrappers.
    internal=['lpr_common/runtime_support.c','lpr_fd/control.c','lpr_block/client.c','lpr_socket.c','lpr_vfs/session.c','lpr_process/syscalls.c']
    for rel in internal:
        t=files[RUNTIME+rel]
        for m in re.finditer(r'lpr_pacha_syscall4\(\s*PACHA\w*FUTEX_WAIT,',t):
            tail=t[m.end():t.find(';',m.end())]
            require('PACHA_WAIT_UNINTERRUPTIBLE' in tail,rel+' internal futex U')
    t=files[RUNTIME+'support/native_wait.h']
    for name in ['lpr_native_ipc_recv_wait', 'lpr_native_fd_wait_writable', 'lpr_native_ipc_call_wait']:
        body=c_function_body(t,name)
        require('PACHA_WAIT_UNINTERRUPTIBLE' in body,name+' internal RPC U')
    body=c_function_body(t,'lpr_native_ipc_call_wait')
    require('lpr_ipc_message' in body and 'if (sent ||' in body,
            'committed synchronous call cannot replay')
    for p in [RUNTIME+'lpr_wait.c',RUNTIME+'lpr_dispatch.c',RUNTIME+'lpr_vfs/ops.c']:
        require('WAIT_UNINTERRUPTIBLE' not in files[p],p+' outward U')
    require('graph->native_not_ready = 1;' in files[RUNTIME+'lpr_wait.c'],'graph NOT_READY output')
    require('*wait_not_ready |= graph->native_not_ready;' in files[RUNTIME+'lpr_wait.c'],'graph output after cleanup')
    for p,t in files.items():
        if p.endswith((".c", ".h")):
            require(not re.search(r'(?:lpr_pacha_syscall3|pacha_syscall3|__pachaos_raw3)\(\s*PACHA\w*FUTEX_WAIT',t),p+' old futex arity')
    return errors

def main():
    files=source_files();errors=check(files)
    assert not errors,errors
    mutations=[]
    for name in ['blockCurrentThreadPreferred','parkApThreadForBlockPreferred','tryWakeWaitTransferLocked']:
        text=files[SCHED];body=function_body(text,name)
        old='!request.wait_uninterruptible' if name.startswith('try') else '!wait_uninterruptible'
        mutations.append((name,SCHED,body,body.replace(old,'false',1)))
    wait_body=function_body(files['kernel/src/syscall/runtime.zig'],'futexWaitMode')
    for effect in ('futex_waiters_lock.lock();', 'readFutexWaitWordLocked(h, proc, user_va, mode);'):
        mutations.append(('WAIT early '+effect, 'kernel/src/syscall/runtime.zig', wait_body, wait_body.replace('    if ((flags &', '    '+effect+'\n    if ((flags &', 1)))
    b=function_body(files[SCHED],'blockCurrentThreadPreferred')
    mutations.append(('T released between check and block',SCHED,b,b.replace('var saved = frame.*;','var saved = frame.*;\n scheduler_state.thread_table.unlock();\n scheduler_state.thread_table.lock();',1)))
    body=c_function_body(files[RUNTIME+'support/native_wait.h'],'lpr_native_ipc_call_wait')
    mutations += [
        ('synchronous call missing U',RUNTIME+'support/native_wait.h',body,body.replace('PACHA_WAIT_UNINTERRUPTIBLE','0')),
        ('committed call replay',RUNTIME+'support/native_wait.h',body,body.replace('if (sent ||','if (')),

        ('signal ignores U',SCHED,'and !ctx.wait_uninterruptible and','and true and'),
        ('retirement omission',SCHED,function_body(files[SCHED],'cancelCurrentWaitToken'),function_body(files[SCHED],'cancelCurrentWaitToken').replace('ctx.wait_uninterruptible = false;','')),
        ('internal missing U',RUNTIME+'lpr_block/client.c','PACHA_WAIT_UNINTERRUPTIBLE','0'),
        ('outward wrongly U',RUNTIME+'lpr_wait.c','PACHA_FD_WAIT_FOREVER,\n                    0);','PACHA_FD_WAIT_FOREVER,\n                    PACHA_WAIT_UNINTERRUPTIBLE);'),
        ('kill waits for U',SCHED,function_body(files[SCHED],'releaseThreadLocked'),function_body(files[SCHED],'releaseThreadLocked').replace('if (!ctx.allocated or ctx.futex_retiring)', 'if (ctx.wait_uninterruptible) return false;\n    if (!ctx.allocated or ctx.futex_retiring)',1)),
    ]
    mutations += [
        ('tick upper bound removed', SCHED, '(lapic_tick_count +| 1) *| 1_000_000', 'lapic_tick_count *| 1_000_000'),
        ('nanosleep ms quantization', 'kernel/src/syscall/runtime.zig', 'waitDeadlineAfterNs(duration_ns)', 'waitDeadlineAfterTicks((duration_ns + 999_999) / 1_000_000)'),
        ('IRQ tick value passed as ns', 'kernel/src/traps.zig', 'wakeExpiredTimers(now_ns orelse scheduler.lapic_tick_count *| 1_000_000)', 'wakeExpiredTimers(scheduler.lapic_tick_count)'),
        ('ns expiry bypass', SCHED, 'now_ns < ctx.wake_deadline_ns', 'false'),
    ]
    timer=function_body(files['kernel/src/traps.zig'],'timerInterruptDispatch')
    call='    _ = scheduler.wakeExpiredTimers(now_ns orelse scheduler.lapic_tick_count *| 1_000_000);\n'
    moved=timer.replace(call,'').replace('    syscalls.completeProcessSignalTimersFromInterrupt',call+'    syscalls.completeProcessSignalTimersFromInterrupt',1)
    mutations += [
        ('S4 thread delivery behind gate', 'kernel/src/traps.zig', timer, moved),
        ('S4 signal timers ahead of gate', 'kernel/src/traps.zig', timer, timer.replace('    syscalls.completeProcessSignalTimersFromInterrupt(scheduler.lapic_tick_count, user_mode);\n','').replace('    if (!tick_elapsed)', '    syscalls.completeProcessSignalTimersFromInterrupt(scheduler.lapic_tick_count, user_mode);\n    if (!tick_elapsed)',1)),
        ('S4 extra T publisher', SCHED, 'fn setWakeDeadlineLocked(ctx: *ThreadContext, deadline_ns: u64) void {', 'fn setWakeDeadlineLocked(ctx: *ThreadContext, deadline_ns: u64) void { clockevent.publishThread(1);'),
        ('S4 publisher in another module', 'kernel/src/syscall/runtime.zig', 'fn nanosleep(', 'fn rogueDeadlinePublisher() void { @import("../clockevent.zig").publishThread(1); }\nfn nanosleep('),
        ('S4 clockevent internal second publisher', 'kernel/src/clockevent.zig', 'pub fn finishThreadDelivery(now_ns: u64, retry: bool) void {', 'pub fn finishThreadDelivery(now_ns: u64, retry: bool) void { publishThread(1);'),
        ('S4 notify on later transition', SCHED, 'if (earlier) clockevent.notifyThreadEarlier();', 'clockevent.notifyThreadEarlier();'),
        ('S4 unbounded batch', SCHED, 'processed == 64', 'false'),
        ('S4 missing release', 'kernel/src/clockevent.zig', '@atomicStore(u64, &thread_deadline_ns, deadline, .release)', '@atomicStore(u64, &thread_deadline_ns, deadline, .monotonic)'),
        ('S4 missing retry', 'kernel/src/clockevent.zig', 'now_ns +| 50_000 else 0', 'now_ns +| 1 else 0'),
        ('S4 removed arm floor', 'kernel/src/clockevent.zig', '@max(deadline, now_ns +| 10_000)', 'deadline'),
    ]
    table=files[SCHED]
    table=table[table.index('const ThreadTableState = struct'):table.index('fn threadDirectory')]
    unlock=function_body(table,'unlock')
    release='const restore_interrupts = self.lock_state.unlockKeepingInterruptsDisabled();'
    notify='if (earlier) clockevent.notifyThreadEarlier();'
    mutations += [
        ('S4 notify while T held', SCHED, unlock, unlock.replace(notify,'').replace(release,notify+'\n'+release)),
        ('S4 publish after T release', SCHED, unlock, unlock.replace(release,'').replace('if (first != self.published_first)',release+'\nif (first != self.published_first)')),
    ]
    mutations += [
        ('F1 physical arm protection removed', 'kernel/src/clockevent.zig', 'deadline <= physical_arm_ns and target >= physical_arm_ns', 'false'),
        ('F2 reset cursor each pass', SCHED, 'var cursor = timer_cursor;', 'var cursor: ?deadline_index.Key = null;'),
        ('F3 tick only sends IPI', 'kernel/src/clockevent.zig', 'if (!Transport.capable()) return;', ''),
        ('F3 missing activation', 'kernel/src/boot/entry.zig', 'activateThreadDeadlines();', 'rearm();'),
    ]
    for label,path,old,new in mutations:
        assert old in files[path],label
        changed=dict(files);changed[path]=changed[path].replace(old,new,1)
        assert check(changed),label
        print('uninterruptible wait injection PASS:',label)
    print('uninterruptible wait ABI/caller/lifetime boundaries PASS')
if __name__=='__main__':main()
