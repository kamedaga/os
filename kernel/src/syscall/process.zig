const process_timer = @import("../state/process_timer.zig");
const std = @import("std");
const abi_root = @import("kernel_abi_root");
const interrupts = @import("../interrupts.zig");
const kernel = @import("../kernel.zig");
const scheduler = @import("../scheduler.zig").connection;
const user_vm = @import("../memory/user_vm.zig");
const user_copy = @import("../user_copy.zig");
const boot_static = @import("../boot/main_static.zig");
const kernel_log = @import("../kernel_log.zig");
const sc = @import("numbers.zig");
const runtime = @import("runtime.zig");
const fd_syscall = @import("fd.zig");
const x86_platform = @import("../arch/x86_64/platform.zig");
const pkru_gate = @import("../syscall_pkru_gate.zig");
const perf = @import("../smp_perf.zig");

const fd_abi = abi_root.fd_abi;
const process_abi = abi_root.process_abi;
const vm_abi = abi_root.vm_abi;
const TrapFrame = interrupts.TrapFrame;
const first_dynamic_fd: kernel.Fd = fd_abi.first_dynamic_fd;
const max_process_map_batch_entries: usize = @intCast(process_abi.process_map_batch_max_entries);
const process_map_batch_entry_size: usize = @intCast(process_abi.process_map_batch_entry_size);

var fork_failure_count: u64 = 0;

fn reportForkFailure(stage: []const u8, status: u64) u64 {
    // Host failure injection cannot access the serial I/O ports.
    if (comptime @import("builtin").is_test) {
        std.debug.print("fork: failure stage={s} status={}\n", .{ stage, status });
        return status;
    }
    const count = @atomicRmw(u64, &fork_failure_count, .Add, 1, .monotonic) +% 1;
    if (count <= 8 or (count & 63) == 0) {
        const store = kernel.vmObjectBackingStoreStats();
        kernel_log.writeFmt(
            "fork: failure stage={s} status={} count={} store_used={} store_capacity={} store_free={}\n",
            .{ stage, status, count, store.used_entries, store.capacity, store.free_entries },
        );
    }
    return status;
}

fn ThreadExitPublishContext(comptime Handler: type) type {
    return struct {
        handler: Handler,
        state: *kernel.KernelState,
        proc: kernel.PrincipalId,
        user_va: u64,
        clear_tid: bool,
        thread_index: usize,
        thread_generation: u32,
        exit_code: u32,

        fn run(raw_context: *anyopaque) void {
            const context: *@This() = @ptrCast(@alignCast(raw_context));
            kernel.persistent_wait.clearThread(context.state, context.proc, context.thread_index, context.thread_generation);
            if (context.clear_tid)
                runtime.clearTidAndWake(context.handler, context.proc, context.user_va);
            context.state.markThreadObjectsExitedBySlot(context.thread_index, context.thread_generation, .exited, context.exit_code);
            _ = wakeTaskFdWaiters(context.handler, context.state, context.proc);
        }
    };
}

fn ProcessExitPublishContext(comptime Handler: type) type {
    return struct {
        handler: Handler,
        state: *kernel.KernelState,
        principal: kernel.PrincipalId,
        exit_state: kernel.TaskObjectState,
        exit_code: u32,
        release_lifecycle: bool,

        fn run(raw_context: *anyopaque) void {
            const context: *@This() = @ptrCast(@alignCast(raw_context));
            context.state.markThreadObjectsExitedForPrincipal(context.principal, context.exit_state, context.exit_code);
            context.state.markProcessObjectsExited(context.principal, context.exit_state, context.exit_code);
            _ = wakeTaskFdWaiters(context.handler, context.state, context.principal);
            if (context.release_lifecycle) {
                scheduler.endPrincipalLifecycle();
                context.release_lifecycle = false;
            }
        }
    };
}

pub const ProcessCloneUserFrame = extern struct {
    r15: u64,
    r14: u64,
    r13: u64,
    r12: u64,
    rbp: u64,
    rbx: u64,
    r11: u64,
    r10: u64,
    r9: u64,
    r8: u64,
    rdi: u64,
    rsi: u64,
    rdx: u64,
    rcx: u64,
    rax: u64,
    rip: u64,
    rsp: u64,
    rflags: u64,
};

comptime {
    std.debug.assert(@sizeOf(ProcessCloneUserFrame) == process_abi.process_clone_user_frame_size);
}

fn protFromBits(bits: u64) ?kernel.VmaProt {
    if ((bits & ~(vm_abi.prot_read | vm_abi.prot_write | vm_abi.prot_exec)) != 0) return null;
    const prot: kernel.VmaProt = .{
        .read = (bits & vm_abi.prot_read) != 0,
        .write = (bits & vm_abi.prot_write) != 0,
        .exec = (bits & vm_abi.prot_exec) != 0,
    };
    return prot;
}

fn pageAlignUp(value: u64) ?u64 {
    if (value > std.math.maxInt(u64) - 4095) return null;
    return (value + 4095) & ~@as(u64, 4095);
}

fn isUserEntryVa(va: u64) bool {
    return va != 0 and user_vm.isUserCanonicalVa(va);
}

fn isUserSignalInhibitRange(start: u64, end: u64) bool {
    return (start == 0 and end == 0) or
        (start < end and user_vm.isUserCanonicalVa(start) and isUserEntryVa(end));
}

fn buildUserTrapFrame(entry_rip: u64, stack_rsp: u64) TrapFrame {
    var frame = std.mem.zeroes(TrapFrame);
    frame.rip = entry_rip;
    frame.cs = @as(u64, boot_static.gdt_user_code_selector) | 0x3;
    frame.rflags = boot_static.user_entry_rflags;
    frame.rsp = stack_rsp;
    frame.ss = @as(u64, boot_static.gdt_user_data_selector) | 0x3;
    return frame;
}

fn cloneUserFrameFromVa(h: anytype, proc: kernel.PrincipalId, frame_va: u64, syscall_frame: *const TrapFrame) ?TrapFrame {
    if (frame_va == 0 or !user_vm.isUserCanonicalVa(frame_va)) return null;
    var user_frame: ProcessCloneUserFrame = undefined;
    const bytes = std.mem.asBytes(&user_frame);
    if (!h.copy_user_bytes_from_va(proc, frame_va, bytes)) return null;
    if (!isUserEntryVa(user_frame.rip) or !isUserEntryVa(user_frame.rsp)) return null;

    var child = syscall_frame.*;
    child.r15 = user_frame.r15;
    child.r14 = user_frame.r14;
    child.r13 = user_frame.r13;
    child.r12 = user_frame.r12;
    child.rbp = user_frame.rbp;
    child.rbx = user_frame.rbx;
    child.r11 = user_frame.r11;
    child.r10 = user_frame.r10;
    child.r9 = user_frame.r9;
    child.r8 = user_frame.r8;
    child.rdi = user_frame.rdi;
    child.rsi = user_frame.rsi;
    child.rdx = user_frame.rdx;
    child.rcx = user_frame.rcx;
    child.rax = 0;
    child.rip = user_frame.rip;
    child.rsp = user_frame.rsp;
    child.rflags = (user_frame.rflags & 0x0000000000200ed5) | 0x2;
    child.cs = @as(u64, boot_static.gdt_user_code_selector) | 0x3;
    child.ss = @as(u64, boot_static.gdt_user_data_selector) | 0x3;
    return child;
}

fn writeProtectForkCowVmas(state: *kernel.KernelState, from: kernel.PrincipalId) u64 {
    const source_table = state.getVmaTable(from) orelse return sc.syscall_err_invalid;
    var active_index: usize = 0;
    while (active_index < source_table.active_count) : (active_index += 1) {
        const entry_index: usize = @intCast(source_table.active_indices.get(@intCast(active_index)).?.*);
        const source_entry = (source_table.entries.get(@intCast(entry_index)).?);
        if (!source_entry.active) continue;
        if (!source_entry.flags.fork_cow and !kernel.KernelState.forkCowEligible(source_entry)) continue;
        if (comptime @import("builtin").is_test) {
            if (ForkPreparationTest.fail_parent_wp_after) |remaining| {
                if (remaining == 0) return sc.syscall_err_map;
                ForkPreparationTest.fail_parent_wp_after = remaining - 1;
            }
        }
        if (comptime ForkProfile.enabled) ForkProfile.add(.cow_vmas, 1);
        if (!user_vm.writeProtectPresentUserPagesForForkCow(from, source_entry.start_va, source_entry.size_bytes)) {
            return sc.syscall_err_map;
        }
    }
    return sc.syscall_ok;
}

fn stateWord(state: kernel.TaskObjectState) u64 {
    return switch (state) {
        .active => process_abi.state_active,
        .exited => process_abi.state_exited,
        .killed => process_abi.state_killed,
        .stopped => process_abi.state_stopped,
        .continued => process_abi.state_continued,
    };
}

fn processRunnable(state: kernel.TaskObjectState) bool {
    return state == .active or state == .continued;
}

fn processAddressSpaceAvailable(state: kernel.TaskObjectState) bool {
    // Mapping control must work without resuming a stopped target.
    return processRunnable(state) or state == .stopped;
}

fn writeProcessStatus(h: anytype, proc: kernel.PrincipalId, out_va: u64, process: kernel.ProcessObject) u64 {
    if (out_va == 0) return sc.syscall_ok;
    if (!h.write_user_u64(proc, out_va + process_abi.status_word_state_offset, stateWord(process.state))) return sc.syscall_err_invalid;
    if (!h.write_user_u64(proc, out_va + process_abi.status_word_exit_code_offset, process.exit_code)) return sc.syscall_err_invalid;
    if (!h.write_user_u64(proc, out_va + process_abi.status_word_id_offset, process.principal_raw)) return sc.syscall_err_invalid;
    if (!h.write_user_u64(proc, out_va + process_abi.status_word_generation_offset, 0)) return sc.syscall_err_invalid;
    return sc.syscall_ok;
}

fn writeThreadStatus(h: anytype, proc: kernel.PrincipalId, out_va: u64, thread: kernel.ThreadObject) u64 {
    if (out_va == 0) return sc.syscall_ok;
    if (!h.write_user_u64(proc, out_va + process_abi.status_word_state_offset, stateWord(thread.state))) return sc.syscall_err_invalid;
    if (!h.write_user_u64(proc, out_va + process_abi.status_word_exit_code_offset, thread.exit_code)) return sc.syscall_err_invalid;
    if (!h.write_user_u64(proc, out_va + process_abi.status_word_id_offset, thread.thread_index)) return sc.syscall_err_invalid;
    if (!h.write_user_u64(proc, out_va + process_abi.status_word_generation_offset, thread.thread_generation)) return sc.syscall_err_invalid;
    return sc.syscall_ok;
}

fn wakeTaskFdWaiters(h: anytype, state: *kernel.KernelState, principal: kernel.PrincipalId) ?kernel.ThreadWakeTarget {
    var wake_targets: [32]kernel.ThreadWakeTarget = undefined;
    while (true) {
        const wake_count = state.takeTaskReadableWaitersForPrincipal(principal, wake_targets[0..]);
        if (wake_count == 0) break;
        _ = fd_syscall.wakeThreadTargets(h, state, wake_targets[0..wake_count]);
    }
    return null;
}

fn wakeThreadTargets(h: anytype, state: *kernel.KernelState, targets: []const kernel.ThreadWakeTarget) void {
    _ = fd_syscall.wakeThreadTargets(h, state, targets);
}

fn closeCloexecFdsWithWakes(
    h: anytype,
    state: *kernel.KernelState,
    principal: kernel.PrincipalId,
) kernel.KernelError!void {
    fd_syscall.closeProcessFdsWithWakes(h, state, principal, true);
}

fn threadObjectIsLive(thread: kernel.ThreadObject) bool {
    const index: usize = @intCast(thread.thread_index);
    const owner: kernel.PrincipalId = @enumFromInt(thread.owner_principal_raw);
    // One table snapshot binds identity and owner to the same live slot.
    return scheduler.threadWakeTargetIsLive(index, thread.thread_generation, owner);
}

fn cleanupProcess(h: anytype, state: *kernel.KernelState, principal: kernel.PrincipalId, exit_state: kernel.TaskObjectState, exit_code: u32) void {
    const process_index = kernel.processIndexFromPrincipal(principal) orelse return;
    // K excludes delivery while T detaches both bindings. Drain before the
    // old AS disappears: cancellation must never copy into a replacement AS.
    scheduler.detachPrincipalIpcBindings(principal);
    state.drainIpcCancellations(h.free_list);
    state.cancelFdWaitGroupsForOwner(principal);
    _ = scheduler.releasePrincipalThreads(principal);
    fd_syscall.closeProcessFdsWithWakes(h, state, principal, false);
    if (!user_vm.lockVmTransaction(principal)) return;
    user_vm.clearUserAddressSpace(principal);
    if (user_vm.getUserSpace(principal)) |space| @import("../thread_identity.zig").retire(state, space, h.free_list);
    state.releasePrincipalNativeMemory(principal, h.free_list);
    state.resetProcessRuntimeTables(process_index);
    user_vm.retireUserAddressSpace(principal);
    user_vm.unlockVmTransaction(principal);
    _ = state.markProcessExited(principal);
    state.markThreadObjectsExitedForPrincipal(principal, exit_state, exit_code);
    state.markProcessObjectsExited(principal, exit_state, exit_code);
    _ = wakeTaskFdWaiters(h, state, principal);
}

fn exitProcessAfterTeardown(
    h: anytype,
    state: *kernel.KernelState,
    principal: kernel.PrincipalId,
    exit_state: kernel.TaskObjectState,
    exit_code: u32,
    frame: *TrapFrame,
) void {
    beginPrincipalLifecycleForSelfExit(h, principal);
    if (!quiescePrincipalForLifecycle(h, state, principal, (state.processDescriptor(principal) orelse unreachable).generation, true)) unreachable;

    const PublishContext = ProcessExitPublishContext(@TypeOf(h));
    var publish_context = PublishContext{
        .handler = h,
        .state = state,
        .principal = principal,
        .exit_state = exit_state,
        .exit_code = exit_code,
        .release_lifecycle = true,
    };
    defer if (publish_context.release_lifecycle) scheduler.endPrincipalLifecycle();
    const publish_callback = scheduler.BeforeCurrentThreadLeaveCallback{
        .context = @ptrCast(&publish_context),
        .run = PublishContext.run,
    };
    h.exit_current_process(
        principal,
        frame,
        h.before_current_thread_leave,
        publish_callback,
    );
}

fn createProcess(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, frame: *TrapFrame) u64 {
    // Decode before any allocation: an unsupported request fails without
    // creating a process that would run with weaker isolation than asked.
    const gate = pkru_gate.decodeCreate(frame.rdi, frame.r9, x86_platform.pku_enabled != 0) catch
        return sc.syscall_err_invalid;
    if ((frame.rsi & ~kernel.fd_known_rights_mask) != 0 or
        (frame.rdx & ~@as(u64, kernel.fd_known_flags_mask)) != 0 or
        frame.r8 > process_abi.process_create_max_grants) return sc.syscall_err_invalid;
    const count: usize = @intCast(frame.r8);
    var grants: [process_abi.process_create_max_grants]process_abi.ProcessFdGrant = undefined;
    const bytes = count * @sizeOf(process_abi.ProcessFdGrant);
    if (count != 0 and (frame.r10 == 0 or frame.r10 > std.math.maxInt(u64) - bytes))
        return sc.syscall_err_invalid;
    for (grants[0..count], 0..) |*grant, i| {
        const address = frame.r10 + i * @sizeOf(process_abi.ProcessFdGrant);
        grant.* = .{
            .source_fd = h.read_user_u64(proc, address) orelse return sc.syscall_err_invalid,
            .target_fd = h.read_user_u64(proc, address + 8) orelse return sc.syscall_err_invalid,
            .rights = h.read_user_u64(proc, address + 16) orelse return sc.syscall_err_invalid,
            .flags = h.read_user_u64(proc, address + 24) orelse return sc.syscall_err_invalid,
        };
    }
    const principal = state.createProcessDescriptorWithUserAddressSpaceChecked(
        "fd-process",
        h.free_list,
        h.user_spaces,
        scheduler.principalSlotReusable,
    ) orelse return sc.syscall_err_alloc;
    var published = false;
    defer if (!published) {
        if (user_vm.lockVmTransaction(principal)) {
            defer user_vm.unlockVmTransaction(principal);
            user_vm.clearUserAddressSpace(principal);
            state.releasePrincipalNativeMemory(principal, h.free_list);
        }
        _ = state.removeProcessDescriptor(principal);
    };
    user_vm.buildEmptyUserAddressSpace(principal, gate) catch |err| return addressSpacePreparationStatus(err);
    state.grantFdsForProcessCreate(proc, principal, grants[0..count], h.free_list) catch |err| {
        return switch (err) {
            kernel.KernelError.TableFull, kernel.KernelError.OutOfFreePages => sc.syscall_err_alloc,
            else => sc.syscall_err_invalid,
        };
    };
    const rights = kernel.fdRightsFromBits(frame.rsi);
    const result = state.createProcessFd(proc, .{
        .principal_raw = @intFromEnum(principal),
        .state = .active,
        .exit_code = 0,
    }, rights, kernel.fdFlagsFromBits(@truncate(frame.rdx)), first_dynamic_fd) catch |err| return switch (err) {
        kernel.KernelError.TableFull => sc.syscall_err_alloc,
        else => sc.syscall_err_invalid,
    };
    published = true;
    return result;
}

fn createThread(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, frame: *TrapFrame) u64 {
    if ((frame.r10 & ~process_abi.thread_known_flags_mask) != 0) return sc.syscall_err_invalid;
    if (!isUserEntryVa(frame.rsi) or !isUserEntryVa(frame.rdx)) return sc.syscall_err_invalid;
    if (frame.r8 != 0 and !user_vm.isUserCanonicalVa(frame.r8)) return sc.syscall_err_invalid;
    const owner = if (frame.rdi == process_abi.process_self_fd)
        proc
    else blk: {
        const process = state.processObjectForFd(proc, @intCast(frame.rdi), .{ .spawn = true, .set_context = true }) orelse return sc.syscall_err_invalid;
        if (!processRunnable(process.state)) return sc.syscall_err_invalid;
        break :blk @as(kernel.PrincipalId, @enumFromInt(process.principal_raw));
    };
    if (!state.hasActivePrincipal(owner)) return sc.syscall_err_invalid;
    const allocated = scheduler.allocateSuspendedThread(owner, h.user_spaces, buildUserTrapFrame(frame.rsi, frame.rdx), h.free_list) orelse return sc.syscall_err_alloc;
    const thread_index = allocated.index;
    if (!scheduler.setThreadBasesGeneration(thread_index, allocated.generation, owner, frame.r8, 0)) {
        _ = scheduler.releaseThreadGeneration(thread_index, allocated.generation, owner);
        return sc.syscall_err_invalid;
    }
    const generation = allocated.generation;
    const rights = kernel.fdRightsFromBits(frame.r9);
    return state.createThreadFd(proc, .{
        .owner_principal_raw = @intFromEnum(owner),
        .thread_index = @intCast(thread_index),
        .thread_generation = generation,
        .state = .active,
        .exit_code = 0,
    }, rights, .{}, first_dynamic_fd) catch |err| {
        _ = scheduler.releaseThreadGeneration(thread_index, allocated.generation, owner);
        return switch (err) {
            kernel.KernelError.TableFull => sc.syscall_err_alloc,
            else => sc.syscall_err_invalid,
        };
    };
}

// These failures occur before publication. Preserve allocation pressure as
// ERR_ALLOC so callers can retry without mistaking it for an invalid mapping.
fn addressSpacePreparationStatus(err: error{ OutOfFreePages, InvalidState }) u64 {
    return switch (err) {
        error.OutOfFreePages => sc.syscall_err_alloc,
        error.InvalidState => sc.syscall_err_map,
    };
}

const ForkProfile = user_copy.ForkProfile;
const ForkStage = enum { validation, descriptor, empty_as, fd, thread_handle, vm_lock, vma, as_metadata, cow_commit, parent_wp, vm_unlock, child_publish, cleanup };
const ForkSample = struct {
    id: u64, owner: u32, tid: usize, cpu: usize, start: u64, last: u64,
    stage: ForkStage = .validation, phases: [16]u64 = @splat(0),
    before: ForkProfile.Row, fd_capacity: usize = 0, vmas: usize = 0,
    ok: bool = false, valid: bool = true,
    fn init(owner: kernel.PrincipalId) @This() {
        const now = ForkProfile.stamp();
        return .{ .id = ForkProfile.nextReport(), .owner = @intFromEnum(owner), .tid = scheduler.currentThread() + 1, .cpu = ForkProfile.cpu(), .start = now, .last = now, .before = ForkProfile.snapshot() };
    }
    fn mark(self: *@This(), next: ForkStage) void {
        const now = ForkProfile.stamp();
        if (now < self.last or ForkProfile.cpu() != self.cpu) {
            self.valid = false;
        } else {
            const sum = @addWithOverflow(self.phases[@intFromEnum(self.stage)], now - self.last);
            if (sum[1] != 0) self.valid = false;
            self.phases[@intFromEnum(self.stage)] = if (sum[1] != 0) std.math.maxInt(u64) else sum[0];
        }
        self.last = now; self.stage = next;
    }
    fn finish(self: *@This()) void {
        self.mark(self.stage);
        const end = self.last;
        const diff = ForkProfile.difference(self.before, ForkProfile.snapshot());
        self.valid = self.valid and diff != null and self.cpu < 64;
        if (self.id == 257) { kernel_log.writeProfileFmt("mc-k1 DROP id=257 capacity=256\n", .{}); return; }
        if (self.id == 0 or self.id > 256) return;
        const counters = diff orelse @as(ForkProfile.Row, @splat(0));
        // No VM/shared/X lock or unpublished-child cleanup remains here.
        // Ring-only output is bounded and deliberately excluded from ticks;
        // native20's outer wall still includes it and measures that overhead.
        kernel_log.writeProfileFmt("mc-k1 BEGIN id={} owner={} tid={} cpu={} start={} end={} ok={} valid={}\n", .{ self.id, self.owner, self.tid, self.cpu, self.start, end, @intFromBool(self.ok), @intFromBool(self.valid) });
        kernel_log.writeProfileFmt("mc-k1 shape id={} fd_capacity={} vmas={} sample_bytes={} counters_bytes={}\n", .{ self.id, self.fd_capacity, self.vmas, @sizeOf(@This()), @sizeOf(ForkProfile.Row) * 64 });
        var base: usize = 0;
        while (base < 16) : (base += 4) {
            const v = self.phases[base..][0..4];
            kernel_log.writeProfileFmt("mc-k1 phase id={} base={} {} {} {} {}\n", .{ self.id, base, v[0],v[1],v[2],v[3] });
        }
        base = 0;
        while (base < 24) : (base += 4) {
            const v = counters[base..][0..4];
            kernel_log.writeProfileFmt("mc-k1 counter id={} base={} {} {} {} {}\n", .{ self.id, base, v[0],v[1],v[2],v[3] });
        }
        kernel_log.writeProfileFmt("mc-k1 END id={}\n", .{self.id});
    }
};

fn cloneCurrentProcessForFork(comptime Scheduler: type, h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, frame: *TrapFrame) u64 {
    var fork_sample: if (ForkProfile.enabled) ForkSample else void = if (ForkProfile.enabled) ForkSample.init(proc) else {};
    defer if (comptime ForkProfile.enabled) fork_sample.finish();

    const rights = kernel.fdRightsFromBits(frame.rdi);
    if ((frame.rsi & ~process_abi.process_clone_known_flags_mask) != 0) return sc.syscall_err_invalid;
    if ((frame.rsi & process_abi.process_clone_flag_current_thread) == 0) return sc.syscall_err_invalid;
    // MMIO/DMA objects retain address and physical identity outside the VMA
    // table.  Until a DONTFORK/pin-aware contract exists, inheriting their FD
    // and reservation metadata without the device PTEs would create stale
    // close-time unmaps or let CPU COW diverge from a live device IOVA.
    if (state.ownerHasPinnedUserObject(proc)) return sc.syscall_err_invalid;

    // Read a caller-supplied frame before allocating child state.  This is a
    // fallible parent-memory operation and must not occur after the parent VM
    // has committed to fork-COW.
    const child_frame = if ((frame.rsi & process_abi.process_clone_flag_user_frame) != 0)
        cloneUserFrameFromVa(h, proc, frame.rdx, frame) orelse return sc.syscall_err_invalid
    else blk: {
        var copied = frame.*;
        copied.rax = 0;
        break :blk copied;
    };

    if (comptime ForkProfile.enabled) fork_sample.mark(.descriptor);
    const child = state.createProcessDescriptorWithUserAddressSpaceChecked(
        "fd-process-clone",
        h.free_list,
        h.user_spaces,
        Scheduler.principalSlotReusable,
    ) orelse return reportForkFailure("process_descriptor", sc.syscall_err_alloc);
    var child_active = true;
    defer if (child_active) {
        if (comptime ForkProfile.enabled) fork_sample.mark(.cleanup);
        if (kernel.processIndexFromPrincipal(child)) |child_index| cleanup: {
            if (!user_vm.lockVmTransaction(child)) break :cleanup;
            defer user_vm.unlockVmTransaction(child);
            user_vm.clearUserAddressSpace(child);
            state.releasePrincipalNativeMemory(child, h.free_list);
            state.resetProcessRuntimeTables(child_index);
        }
        _ = state.removeProcessDescriptor(child);
    };

    if (comptime ForkProfile.enabled) fork_sample.mark(.empty_as);
    // The child continues the parent's image, so it must keep the parent's
    // SYSCALL admission; without the copy fork would be a way to drop it.
    const parent_gate = user_vm.syscallPkruGate(proc) orelse return sc.syscall_err_invalid;
    user_vm.buildEmptyUserAddressSpace(child, parent_gate) catch |err|
        return reportForkFailure("address_space", addressSpacePreparationStatus(err));
    if (comptime ForkProfile.enabled) fork_sample.mark(.fd);
    const source_table = state.getFdTableConst(proc) orelse return sc.syscall_err_invalid;
    if (comptime ForkProfile.enabled) fork_sample.fd_capacity = source_table.capacity;
    state.ensureFdTableCapacity(child, source_table.capacity, h.free_list) catch
        return reportForkFailure("fd_table_capacity", sc.syscall_err_alloc);
    state.cloneFdTableForFork(proc, child) catch |err| return switch (err) {
        kernel.KernelError.TableFull, kernel.KernelError.OutOfFreePages => reportForkFailure("fd_table", sc.syscall_err_alloc),
        else => sc.syscall_err_invalid,
    };

    // Allocate every remaining fallible resource before committing parent
    // VM metadata.  The child remains suspended and its process FD cannot be
    // observed until this syscall returns.
    if (comptime ForkProfile.enabled) fork_sample.mark(.thread_handle);
    const allocated = Scheduler.allocateSuspendedThread(child, h.user_spaces, child_frame, h.free_list) orelse
        return reportForkFailure("thread", sc.syscall_err_alloc);
    const thread_index = allocated.index;
    var thread_active = true;
    defer {
        if (thread_active) {
            if (comptime ForkProfile.enabled) fork_sample.mark(.cleanup);
            _ = Scheduler.releaseThreadGeneration(thread_index, allocated.generation, child);
        }
    }
    if (!Scheduler.copyCurrentThreadStateToGeneration(thread_index, allocated.generation, child)) {
        return sc.syscall_err_not_ready;
    }
    if (!Scheduler.setThreadBasesGeneration(thread_index, allocated.generation, child, Scheduler.currentFsBase(), Scheduler.currentGsBase())) {
        return sc.syscall_err_invalid;
    }
    const process_fd = state.createProcessFd(proc, .{
        .principal_raw = @intFromEnum(child),
        .state = .active,
        .exit_code = 0,
    }, rights, .{}, first_dynamic_fd) catch |err| return switch (err) {
        kernel.KernelError.TableFull, kernel.KernelError.OutOfFreePages => reportForkFailure("process_fd", sc.syscall_err_alloc),
        else => sc.syscall_err_invalid,
    };
    var process_fd_active = true;
    defer if (process_fd_active) {
        if (comptime ForkProfile.enabled) fork_sample.mark(.cleanup);
        state.closeFdWithFreeList(proc, process_fd, h.free_list) catch {};
    };

    // VMA metadata and the shared native-COW pool form one VM transaction.
    // Pair locking keeps the parent/child page-table handoff atomic while the
    // shared-object lock protects cross-address-space VMO/COW state.
    {
        if (comptime ForkProfile.enabled) fork_sample.mark(.vm_lock);
        if (!user_vm.lockVmTransactionPair(proc, child)) {
            return reportForkFailure("vm_lock", sc.syscall_err_map);
        }
        defer user_vm.unlockVmTransactionPair(proc, child);
        if (comptime ForkProfile.enabled) {
            fork_sample.mark(.vma);
            fork_sample.vmas = if (state.getVmaTable(proc)) |table| table.active_count else 0;
        }
        state.cloneVmaTableForFork(proc, child) catch |err| return switch (err) {
            kernel.KernelError.TableFull, kernel.KernelError.OutOfFreePages => reportForkFailure("vma_table", sc.syscall_err_alloc),
            else => sc.syscall_err_invalid,
        };
        // Clone all fallible child address-space metadata before committing
        // the parent.  Marking every eligible parent VMA COW before the first
        // write-protect makes even a partially failed PTE pass recoverable:
        // any resulting RO page takes the normal COW write-fault path.
        if (comptime ForkProfile.enabled) fork_sample.mark(.as_metadata);
        user_vm.cloneAddressSpaceMetadataForFork(proc, child) catch |err|
            return reportForkFailure("page_table_clone", addressSpacePreparationStatus(err));
        if (comptime ForkProfile.enabled) fork_sample.mark(.cow_commit);
        state.markForkCowVmasCommitted(proc);
        if (comptime ForkProfile.enabled) fork_sample.mark(.parent_wp);
        const protect_status = writeProtectForkCowVmas(state, proc);
        if (protect_status != sc.syscall_ok) {
            return reportForkFailure("parent_write_protect", protect_status);
        }
        // Dirty COW tables remain shared and immutable. The child has no
        // inherited leaf PTEs and the parent's writable PTEs have been revoked
        // above. Detach on the first write, after invalidating that writer's
        // entire VMA, rather than copying all dirty pages before fork returns.
        // In particular, fork followed by exec need not copy untouched heaps.
        if (comptime ForkProfile.enabled) fork_sample.mark(.vm_unlock);
    }
    // Publish the child to the scheduler only after the parent has a durable
    // process handle.  Before this point every rollback can release a
    // suspended context without racing an AP that already entered the child.
    if (comptime ForkProfile.enabled) fork_sample.mark(.child_publish);
    if (!Scheduler.markThreadReadyGeneration(thread_index, allocated.generation, child, true)) {
        return sc.syscall_err_not_ready;
    }
    process_fd_active = false;
    thread_active = false;
    child_active = false;

    if (comptime ForkProfile.enabled) fork_sample.ok = true;
    return process_fd;
}

// Host tests replace only privileged/lifecycle boundaries. Resource ownership,
// syscall status and rollback execute the production transaction above.
pub const ForkPreparationTest = if (@import("builtin").is_test) struct {
    pub var fail_parent_wp_after: ?usize = null;
    pub fn run(comptime Scheduler: type, h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, frame: *TrapFrame) u64 {
        return cloneCurrentProcessForFork(Scheduler, h, state, proc, frame);
    }
} else struct {};

fn controlThreadContext(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, frame: *TrapFrame) u64 {
    if (frame.rdi > std.math.maxInt(kernel.Fd) or frame.rdx == 0 or
        frame.r10 != process_abi.thread_user_context_size or
        (frame.rsi != process_abi.thread_context_get and frame.rsi != process_abi.thread_context_set))
        return sc.syscall_err_invalid;
    const writing = frame.rsi == process_abi.thread_context_set;
    const thread = state.threadObjectForFd(proc, @intCast(frame.rdi), if (writing) .{ .set_context = true } else .{ .inspect = true }) orelse return sc.syscall_err_invalid;
    if (!processAddressSpaceAvailable(thread.state) or !threadObjectIsLive(thread)) return sc.syscall_err_invalid;
    const owner: kernel.PrincipalId = @enumFromInt(thread.owner_principal_raw);
    const index: usize = @intCast(thread.thread_index);
    var context: process_abi.ThreadUserContext = undefined;
    if (!writing) {
        if (!scheduler.getControlledThreadContext(index, thread.thread_generation, owner, &context))
            return sc.syscall_err_not_ready;
        return if (h.copy_bytes_to_user_va(proc, frame.rdx, std.mem.asBytes(&context)))
            sc.syscall_ok
        else
            sc.syscall_err_invalid;
    }
    // Copy and validate the entire caller image before touching the target.
    if (!h.copy_user_bytes_from_va(proc, frame.rdx, std.mem.asBytes(&context)) or
        context.size != process_abi.thread_user_context_size or
        context.xstate_features != process_abi.signal_xstate_feature_mask or
        context.reserved[0] != 0 or context.reserved[1] != 0 or context.reserved[2] != 0 or
        context.pkru > std.math.maxInt(u32) or
        // With FSGSBASE a thread may hold any canonical base, so a GET of it
        // must SET back; a non-canonical one would fault the kernel's write.
        !x86_platform.isCanonicalBase(context.fs_base) or !x86_platform.isCanonicalBase(context.gs_base) or
        !x86_platform.validateUserXState(&context.xstate)) return sc.syscall_err_invalid;
    var registers: TrapFrame = undefined;
    inline for (std.meta.fields(TrapFrame)) |field|
        @field(registers, field.name) = @field(context.registers, field.name);
    if (!validReturnedSignalContext(&registers)) return sc.syscall_err_invalid;
    // User IF must stay enabled; IOPL, NT, VM and reserved flags cannot escape
    // through the externally controlled return frame.
    context.registers.rflags = (context.registers.rflags & 0x0020_0ed5) | 0x202;
    return if (scheduler.setControlledThreadContext(index, thread.thread_generation, owner, &context))
        sc.syscall_ok
    else
        sc.syscall_err_not_ready;
}

fn startThread(state: *kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd) u64 {
    const thread = state.threadObjectForFd(proc, fd, .{ .start = true }) orelse return sc.syscall_err_invalid;
    if (!processRunnable(thread.state) or !threadObjectIsLive(thread)) return sc.syscall_err_invalid;
    if (!scheduler.markThreadReadyGeneration(@intCast(thread.thread_index), thread.thread_generation, @enumFromInt(thread.owner_principal_raw), true)) return sc.syscall_err_invalid;
    return sc.syscall_ok;
}

fn killThread(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, code: u32) u64 {
    const thread = state.threadObjectForFd(proc, fd, .{ .kill = true }) orelse return sc.syscall_err_invalid;
    if (thread.state.isTerminal()) return sc.syscall_ok;
    if (threadObjectIsLive(thread)) {
        // This syscall returns to its caller. Self termination must instead
        // use THREAD_EXIT, which cannot return to the released user context.
        if (thread.thread_index == scheduler.currentThread()) return sc.syscall_err_invalid;
        // In particular, a remote CPU may still be executing this generation.
        // Never release a shared-memory lock based on an uncompleted kill.
        if (!scheduler.releaseThreadGeneration(@intCast(thread.thread_index), thread.thread_generation, @enumFromInt(thread.owner_principal_raw))) return sc.syscall_err_not_ready;
        kernel.persistent_wait.clearThread(state, @enumFromInt(thread.owner_principal_raw), @intCast(thread.thread_index), thread.thread_generation);
    }
    state.markThreadObjectsExitedBySlot(thread.thread_index, thread.thread_generation, .killed, code);
    _ = wakeTaskFdWaiters(h, state, @enumFromInt(thread.owner_principal_raw));
    return sc.syscall_ok;
}

fn publishPrincipalLifecycleState(
    state: *kernel.KernelState,
    target: kernel.PrincipalId,
    object_state: kernel.TaskObjectState,
    code: u32,
) void {
    state.markProcessObjectsExited(target, object_state, code);
    state.markThreadObjectsExitedForPrincipal(target, object_state, code);
}

/// Self-exit participates in the same admission barrier as remote stop/kill.
/// PROCESS_EXIT enters with the global kernel-state lock held.  If another
/// thread of this process is already waiting for that lock, retaining it while
/// waiting for remote CPU quiescence creates a cycle: the waiter is in ring 0
/// and therefore cannot be stopped by the lifecycle IPI.  Publish the target
/// before dropping the lock so such an admitted waiter returns NOT_READY at
/// dispatch's existing lifecycle check instead of starting more state work.
fn beginPrincipalLifecycleForSelfExit(h: anytype, target: kernel.PrincipalId) void {
    const drop_lock = h.before_current_thread_leave orelse unreachable;
    const reacquire_lock = h.reacquire_kernel_state_lock orelse unreachable;
    // Reserve this target before releasing the state lock.  A remote stop or
    // kill can then use the global lifecycle gate for another target, but it
    // cannot acquire that gate for this self-exit and wait on this ring-0 CPU.
    if (!scheduler.reservePrincipalSelfExit(target)) unreachable;
    while (!scheduler.tryBeginReservedPrincipalLifecycle(target)) {
        // Another principal may be quiescing with the global lifecycle gate.
        // Yield the state lock so that owner can reacquire it, publish its
        // terminal state, and release the gate before this exit retries.
        drop_lock.run(drop_lock.context);
        asm volatile ("sti; pause; cli" ::: .{ .memory = true });
        reacquire_lock.run(reacquire_lock.context);
    }
}

/// Stop every context, let in-flight target syscalls reach the admission
/// barrier, then scan once more while the kernel-state lock excludes external
/// thread creation. The current CPU may be ignored only for self-stop.
fn quiescePrincipalForLifecycle(h: anytype, state: *kernel.KernelState, target: kernel.PrincipalId, generation: u32, ignore_current_cpu: bool) bool {
    const drop_lock = h.before_current_thread_leave orelse return false;
    const reacquire_lock = h.reacquire_kernel_state_lock orelse return false;
    const current_cpu = scheduler.currentCpu();
    const ignored_cpu: ?usize = if (ignore_current_cpu) current_cpu else null;
    while (true) {
        _ = scheduler.stopPrincipalThreads(target);
        drop_lock.run(drop_lock.context);
        if (ignore_current_cpu) {
            scheduler.waitForRemotePrincipalQuiescence(target);
        } else {
            scheduler.waitForPrincipalQuiescence(target);
        }
        reacquire_lock.run(reacquire_lock.context);
        // Only scalar identity crosses K drop. Reject reuse before rescanning
        // threads or allowing the caller to clean up the replacement process.
        const descriptor = state.processDescriptor(target) orelse return false;
        if (descriptor.generation != generation) return false;
        // An already-entered THREAD_CREATE can finish only while the lock is
        // dropped. Catch its context before deciding teardown is safe.
        _ = scheduler.stopPrincipalThreads(target);
        if (!scheduler.principalRunningExcept(target, ignored_cpu)) return true;
    }
}

fn killProcess(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, code: u32, frame: *TrapFrame) u64 {
    const existing = state.processObjectForFd(proc, fd, .{ .kill = true }) orelse return sc.syscall_err_invalid;
    const target: kernel.PrincipalId = @enumFromInt(existing.principal_raw);
    if (existing.state == .exited or existing.state == .killed) return sc.syscall_err_invalid;
    if (target == proc) {
        exitProcessAfterTeardown(h, state, proc, .killed, code, frame);
        return frame.rax;
    }
    if (!state.hasActivePrincipal(target)) return sc.syscall_err_invalid;
    if (!scheduler.tryBeginPrincipalLifecycle(target)) {
        if (!scheduler.principalLifecycleTargets(target)) return sc.syscall_err_not_ready;
        return if (scheduler.requestPrincipalLifecycleAction(target, .kill, code))
            sc.syscall_ok
        else
            sc.syscall_err_not_ready;
    }
    defer scheduler.endPrincipalLifecycle();
    if (!quiescePrincipalForLifecycle(h, state, target, existing.generation, false)) return sc.syscall_err_not_ready;
    cleanupProcess(h, state, target, .killed, code);
    return sc.syscall_ok;
}

fn signalProcess(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, signo: u32, frame: *TrapFrame) u64 {
    if (signo == 0 or signo > process_abi.signal_max) return sc.syscall_err_invalid;
    if (signo == process_abi.signal_kill) {
        if (fd == process_abi.process_self_fd) {
            exitProcessAfterTeardown(h, state, proc, .killed, signo, frame);
            return frame.rax;
        }
        return killProcess(h, state, proc, fd, signo, frame);
    }
    const target = if (fd == process_abi.process_self_fd)
        proc
    else blk: {
        const process = state.processObjectForFd(proc, fd, .{ .kill = true }) orelse return sc.syscall_err_invalid;
        if (!processRunnable(process.state)) return sc.syscall_err_invalid;
        break :blk @as(kernel.PrincipalId, @enumFromInt(process.principal_raw));
    };
    if (!state.hasActivePrincipal(target)) return sc.syscall_err_invalid;
    _ = scheduler.deliverSignal(
        state,
        target,
        (state.processDescriptor(target) orelse return sc.syscall_err_invalid).generation,
        signo,
        sc.syscall_err_not_ready,
    ) orelse return sc.syscall_err_not_ready;
    return sc.syscall_ok;
}

fn signalThread(state: *kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, signo: u32) u64 {
    if (signo == 0 or signo > process_abi.signal_max or signo == process_abi.signal_kill)
        return sc.syscall_err_invalid;
    const thread = state.threadObjectForFd(proc, fd, .{ .process_signal = true }) orelse return sc.syscall_err_invalid;
    if (!processRunnable(thread.state) or !threadObjectIsLive(thread)) return sc.syscall_err_invalid;
    _ = scheduler.deliverThreadSignal(@enumFromInt(thread.owner_principal_raw), @intCast(thread.thread_index), thread.thread_generation, signo, sc.syscall_err_not_ready) orelse
        return sc.syscall_err_not_ready;
    return sc.syscall_ok;
}

const NativeSignalFrame = extern struct {
    magic: u64,
    size: u32,
    signo: u32,
    pkru: u64,
    xstate_features: u64,
    context: TrapFrame,
    x_state: [process_abi.signal_xstate_size]u8,
};

comptime {
    if (@offsetOf(NativeSignalFrame, "size") != process_abi.signal_frame_size_offset or
        @offsetOf(NativeSignalFrame, "signo") != process_abi.signal_frame_signo_offset or
        @offsetOf(NativeSignalFrame, "pkru") != process_abi.signal_frame_pkru_offset or
        @offsetOf(NativeSignalFrame, "xstate_features") != process_abi.signal_frame_xstate_features_offset)
        @compileError("native signal frame header offsets mismatch");
    if (@offsetOf(NativeSignalFrame, "context") != process_abi.signal_frame_context_offset) @compileError("native signal frame context offset mismatch");
    if (@offsetOf(NativeSignalFrame, "x_state") != process_abi.signal_frame_xstate_offset) @compileError("native signal frame xstate offset mismatch");
    if (@sizeOf(NativeSignalFrame) != process_abi.signal_frame_size) @compileError("native signal frame size mismatch");
}

fn validReturnedSignalContext(context: *const TrapFrame) bool {
    return @import("../arch/x86_64/platform.zig").validUserSelectors(context.cs, context.ss) and
        isUserEntryVa(context.rip) and isUserEntryVa(context.rsp);
}

fn trapFrameFromProcessCloneUserFrame(user_frame: *const ProcessCloneUserFrame) TrapFrame {
    var frame = buildUserTrapFrame(user_frame.rip, user_frame.rsp);
    frame.r15 = user_frame.r15;
    frame.r14 = user_frame.r14;
    frame.r13 = user_frame.r13;
    frame.r12 = user_frame.r12;
    frame.rbp = user_frame.rbp;
    frame.rbx = user_frame.rbx;
    frame.r11 = user_frame.r11;
    frame.r10 = user_frame.r10;
    frame.r9 = user_frame.r9;
    frame.r8 = user_frame.r8;
    frame.rdi = user_frame.rdi;
    frame.rsi = user_frame.rsi;
    frame.rdx = user_frame.rdx;
    frame.rcx = user_frame.rcx;
    frame.rax = user_frame.rax;
    frame.rflags = (user_frame.rflags & 0x0000_0000_0020_0ed5) | 0x2;
    return frame;
}

fn deliverPendingSignalToUserFrame(
    h: anytype,
    proc: kernel.PrincipalId,
    frame: *TrapFrame,
    user_frame_va: u64,
) u64 {
    const body_start = perf.runtimeTimestamp(.pending_frame);
    defer {
        perf.runtimeAdd(.pending_frame, .body_calls, 1);
        perf.runtimeElapsed(.pending_frame, .body_cycles, body_start);
    }
    if (user_frame_va == 0 or !user_vm.isUserCanonicalVa(user_frame_va)) {
        perf.runtimeAdd(.pending_frame, .invalid, 1);
        return sc.syscall_err_invalid;
    }
    var user_frame: ProcessCloneUserFrame = undefined;
    const copy_start = perf.runtimeTimestamp(.pending_frame);
    const Hook = switch (@typeInfo(@TypeOf(h))) {
        .pointer => |pointer| pointer.child,
        else => @TypeOf(h),
    };
    const staged = if (comptime @hasField(Hook, "pending_signal_frame_snapshot")) h.pending_signal_frame_snapshot else null;
    const copied = if (staged) |snapshot| blk: {
        // The entry probe checked the destination derived from this exact
        // frame. A second userspace read could swap RSP after that probe.
        user_frame = snapshot.*;
        break :blk true;
    } else h.copy_user_bytes_from_va(proc, user_frame_va, std.mem.asBytes(&user_frame));
    const valid = copied and isUserEntryVa(user_frame.rip) and isUserEntryVa(user_frame.rsp);
    perf.runtimeAdd(.pending_frame, .copy_calls, 1);
    perf.runtimeElapsed(.pending_frame, .copy_cycles, copy_start);
    if (!valid) {
        perf.runtimeAdd(.pending_frame, .invalid, 1);
        return sc.syscall_err_invalid;
    }
    if (scheduler.currentSignalStack()) |stack| {
        if (@import("../signal_stack.zig").contains(stack.base, stack.size, frame.rsp))
            return sc.syscall_err_invalid;
    }
    const claim_start = perf.runtimeTimestamp(.pending_frame);
    const claim_result = scheduler.claimCurrentSignalForUserReturn(user_frame.rip);
    perf.runtimeAdd(.pending_frame, .claim_calls, 1);
    perf.runtimeElapsed(.pending_frame, .claim_cycles, claim_start);
    const claimed = claim_result orelse {
        perf.runtimeAdd(.pending_frame, .no_claim, 1);
        return sc.syscall_ok;
    };
    perf.runtimeAdd(.pending_frame, .claimed, 1);
    const destination = @import("../signal_stack.zig").layout(claimed.scratch_base, claimed.scratch_size, user_frame.rsp) orelse {
        scheduler.restoreClaimedSignal(claimed);
        perf.runtimeAdd(.pending_frame, .invalid, 1);
        return sc.syscall_err_invalid;
    };
    const signal_frame_va = destination.frame_va;
    var signal_frame = NativeSignalFrame{
        .magic = process_abi.signal_frame_magic,
        .size = process_abi.signal_frame_size,
        .signo = claimed.signo,
        .pkru = undefined,
        .xstate_features = process_abi.signal_xstate_feature_mask,
        .context = trapFrameFromProcessCloneUserFrame(&user_frame),
        .x_state = undefined,
    };
    // The GPRs are the caller-supplied frame, but PKRU (like XState) is the
    // issuing thread's saved value. The ABI leaves it to the receiver to
    // replace it when the supplied GPRs belong to another protection domain.
    if (!scheduler.copyCurrentSignalState(&signal_frame.x_state, &signal_frame.pkru) or
        !h.copy_bytes_to_user_va(proc, signal_frame_va, std.mem.asBytes(&signal_frame)))
    {
        scheduler.restoreClaimedSignal(claimed);
        perf.runtimeAdd(.pending_frame, .invalid, 1);
        return sc.syscall_err_invalid;
    }
    frame.rdi = signal_frame_va;
    frame.rip = claimed.entry;
    frame.rsp = destination.runtime_rsp;
    return sc.syscall_ok;
}

fn writeSignalTimerState(
    h: anytype,
    proc: kernel.PrincipalId,
    out_va: u64,
    state: process_timer.State,
) u64 {
    if (out_va == 0) return sc.syscall_err_invalid;
    if (!h.write_user_u64(
        proc,
        out_va + process_abi.signal_timer_state_signo_offset,
        state.signo,
    )) return sc.syscall_err_invalid;
    if (!h.write_user_u64(
        proc,
        out_va + process_abi.signal_timer_state_remaining_ticks_offset,
        state.remaining_ticks,
    )) return sc.syscall_err_invalid;
    if (!h.write_user_u64(
        proc,
        out_va + process_abi.signal_timer_state_interval_ticks_offset,
        state.interval_ticks,
    )) return sc.syscall_err_invalid;
    return sc.syscall_ok;
}

fn signalControl(h: anytype, proc: kernel.PrincipalId, frame: *TrapFrame) u64 {
    const state = h.state;
    switch (frame.rdi) {
        process_abi.signal_ctl_register => {
            var registration: process_abi.SignalRegistration = undefined;
            if (!h.copy_user_bytes_from_va(proc, frame.rsi, std.mem.asBytes(&registration)))
                return sc.syscall_err_invalid;
            const entry = registration.entry;
            const inhibit_start = registration.inhibit_start;
            const inhibit_end = registration.inhibit_end;
            const inhibit_secondary_start = registration.inhibit_secondary_start;
            const inhibit_secondary_end = registration.inhibit_secondary_end;
            if ((registration.flags & ~process_abi.signal_registration_process_owner) != 0 or
                !@import("../signal_stack.zig").scratchRegistrationValid(registration.scratch_base, registration.scratch_size, entry, inhibit_start, inhibit_end))
                return sc.syscall_err_invalid;
            if (!isUserEntryVa(entry) or
                !isUserSignalInhibitRange(inhibit_start, inhibit_end) or
                !isUserSignalInhibitRange(inhibit_secondary_start, inhibit_secondary_end) or
                (inhibit_start != inhibit_end and (entry < inhibit_start or entry >= inhibit_end)))
            {
                return sc.syscall_err_invalid;
            }
            return if (scheduler.configureCurrentSignalDelivery(
                entry,
                inhibit_start,
                inhibit_end,
                inhibit_secondary_start,
                inhibit_secondary_end,
                registration.scratch_base,
                registration.scratch_size,
                (registration.flags & process_abi.signal_registration_process_owner) != 0,
            )) sc.syscall_ok else sc.syscall_err_not_ready;
        },
        process_abi.signal_ctl_set_mask => {
            return if (scheduler.setCurrentSignalBlockedMask(frame.rsi)) sc.syscall_ok else sc.syscall_err_not_ready;
        },
        process_abi.signal_ctl_return => {
            var returned: NativeSignalFrame = undefined;
            if (!h.copy_user_bytes_from_va(proc, frame.rsi, std.mem.asBytes(&returned))) return sc.syscall_err_invalid;
            if (returned.magic != process_abi.signal_frame_magic or
                (returned.size != process_abi.signal_frame_size and returned.size != process_abi.fault_frame_size) or
                returned.xstate_features != process_abi.signal_xstate_feature_mask or
                returned.pkru > std.math.maxInt(u32) or
                // Without PKE, writePkru is a no-op: accepting a nonzero value
                // would report a restore that never reaches hardware.
                (x86_platform.pku_enabled == 0 and returned.pkru != 0) or
                (if (returned.size == process_abi.fault_frame_size) returned.signo != 0 else returned.signo == 0 or returned.signo > process_abi.signal_max) or
                !validReturnedSignalContext(&returned.context) or
                !x86_platform.validateUserXState(&returned.x_state))
            {
                return sc.syscall_err_invalid;
            }
            returned.context.rflags &= ~(@as(u64, 3) << 12);
            returned.context.rflags &= ~(@as(u64, 1) << 14);
            returned.context.rflags &= ~(@as(u64, 1) << 17);
            returned.context.rflags |= (@as(u64, 1) << 1) | (@as(u64, 1) << 9);
            // One transition: fault completion only for a matched fault frame,
            // and the frame is installed only after state commit succeeded.
            const fault_va: ?u64 = if (returned.size == process_abi.fault_frame_size) frame.rsi else null;
            if (!scheduler.restoreCurrentSignalReturn(fault_va, &returned.x_state, @intCast(returned.pkru)))
                return sc.syscall_err_invalid;
            frame.* = returned.context;
            return returned.context.rax;
        },
        process_abi.signal_ctl_deliver_pending_frame => {
            return deliverPendingSignalToUserFrame(h, proc, frame, frame.rsi);
        },
        process_abi.signal_ctl_get_timer => {
            return writeSignalTimerState(
                h,
                proc,
                frame.rsi,
                process_timer.get(state, proc, (state.processDescriptor(proc) orelse return sc.syscall_err_invalid).generation, scheduler.lapic_tick_count),
            );
        },
        process_abi.signal_ctl_set_timer => {
            const signo: u32 = @truncate(frame.rsi);
            if (signo == 0 or signo > process_abi.signal_max)
                return sc.syscall_err_invalid;
            const old = process_timer.set(
                state,
                proc,
                (state.processDescriptor(proc) orelse return sc.syscall_err_invalid).generation,
                signo,
                frame.rdx,
                frame.r10,
                scheduler.lapic_tick_count,
            );
            return if (frame.r8 == 0)
                sc.syscall_ok
            else
                writeSignalTimerState(h, proc, frame.r8, old);
        },
        process_abi.signal_ctl_register_fault => {
            const entry = frame.rsi;
            const stack_base = frame.rdx;
            const stack_size = frame.r10;
            if (entry == 0 and stack_base == 0 and stack_size == 0)
                return if (scheduler.configureCurrentFaultDelivery(0, 0, 0)) sc.syscall_ok else sc.syscall_err_not_ready;
            const minimum_stack = process_abi.fault_frame_size + process_abi.signal_runtime_stack_size + 63;
            const stack_end = std.math.add(u64, stack_base, stack_size) catch return sc.syscall_err_invalid;
            if (!isUserEntryVa(entry) or !isUserEntryVa(stack_base) or
                !isUserEntryVa(stack_end) or stack_size < minimum_stack)
                return sc.syscall_err_invalid;
            return if (scheduler.configureCurrentFaultDelivery(entry, stack_base, stack_size)) sc.syscall_ok else sc.syscall_err_not_ready;
        },
        process_abi.signal_ctl_set_pending_hint => {
            if (frame.rsi != 0 and !isUserEntryVa(frame.rsi)) return sc.syscall_err_invalid;
            return if (scheduler.setCurrentSignalPendingHint(frame.rsi))
                sc.syscall_ok
            else
                sc.syscall_err_not_ready;
        },
        process_abi.signal_ctl_set_thread_pending_hint => {
            if (frame.rsi != 0 and !isUserEntryVa(frame.rsi)) return sc.syscall_err_invalid;
            return if (scheduler.setCurrentThreadSignalPendingHint(frame.rsi))
                sc.syscall_ok
            else
                sc.syscall_err_not_ready;
        },
        else => return sc.syscall_err_invalid,
    }
}

fn stopProcess(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, code: u32, frame: *TrapFrame) u64 {
    const existing = state.processObjectForFd(proc, fd, .{ .kill = true }) orelse return sc.syscall_err_invalid;
    const target: kernel.PrincipalId = @enumFromInt(existing.principal_raw);
    if (!processRunnable(existing.state) and existing.state != .stopped) return sc.syscall_err_invalid;
    if (!state.hasActivePrincipal(target)) return sc.syscall_err_invalid;
    if (h.before_current_thread_leave == null or h.reacquire_kernel_state_lock == null) {
        return sc.syscall_err_not_ready;
    }
    if (!scheduler.tryBeginPrincipalLifecycle(target)) {
        if (!scheduler.principalLifecycleTargets(target)) return sc.syscall_err_not_ready;
        return if (scheduler.requestPrincipalLifecycleAction(target, .stop, code))
            sc.syscall_ok
        else
            sc.syscall_err_not_ready;
    }
    if (!quiescePrincipalForLifecycle(h, state, target, existing.generation, target == proc)) {
        scheduler.endPrincipalLifecycle();
        return sc.syscall_err_not_ready;
    }

    const pending = scheduler.takePrincipalLifecycleAction(target);
    switch (pending.action) {
        .kill => {
            scheduler.endPrincipalLifecycle();
            if (target == proc) {
                exitProcessAfterTeardown(h, state, proc, .killed, pending.code, frame);
                return frame.rax;
            }
            cleanupProcess(h, state, target, .killed, pending.code);
            return sc.syscall_ok;
        },
        .continue_process => {
            _ = scheduler.continuePrincipalThreads(target);
            publishPrincipalLifecycleState(state, target, .continued, pending.code);
            scheduler.endPrincipalLifecycle();
            return sc.syscall_ok;
        },
        .none => publishPrincipalLifecycleState(state, target, .stopped, code),
        .stop => publishPrincipalLifecycleState(state, target, .stopped, pending.code),
    }

    scheduler.endPrincipalLifecycle();
    if (target != proc) return sc.syscall_ok;
    if (scheduler.parkStoppedCurrentThread(frame, sc.syscall_ok, h.before_current_thread_leave)) {
        return frame.rax;
    }
    return sc.syscall_ok;
}

fn continueProcess(state: *kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, code: u32) u64 {
    const existing = state.processObjectForFd(proc, fd, .{ .kill = true }) orelse return sc.syscall_err_invalid;
    const target: kernel.PrincipalId = @enumFromInt(existing.principal_raw);
    if (!state.hasActivePrincipal(target)) return sc.syscall_err_invalid;
    if (!scheduler.tryBeginPrincipalLifecycle(target)) {
        if (!scheduler.principalLifecycleTargets(target)) return sc.syscall_err_not_ready;
        return if (scheduler.requestPrincipalLifecycleAction(target, .continue_process, code))
            sc.syscall_ok
        else
            sc.syscall_err_not_ready;
    }
    defer scheduler.endPrincipalLifecycle();
    if (existing.state != .stopped) {
        return if (processRunnable(existing.state)) sc.syscall_ok else sc.syscall_err_invalid;
    }
    _ = scheduler.continuePrincipalThreads(target);
    publishPrincipalLifecycleState(state, target, .continued, code);
    return sc.syscall_ok;
}

fn waitProcess(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, out_va: u64) u64 {
    const process = state.processObjectForFd(proc, fd, .{ .wait = true }) orelse return sc.syscall_err_invalid;
    if (!process.state.isTerminal()) return sc.syscall_err_not_ready;
    return writeProcessStatus(h, proc, out_va, process);
}

fn waitThread(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, out_va: u64) u64 {
    const thread = state.threadObjectForFd(proc, fd, .{ .wait = true }) orelse return sc.syscall_err_invalid;
    if (!thread.state.isTerminal()) return sc.syscall_err_not_ready;
    return writeThreadStatus(h, proc, out_va, thread);
}

const ProcessMapRequest = struct {
    vmo_fd: kernel.Fd,
    target_va: u64,
    size_bytes: u64,
    aligned_size: u64,
    prot: kernel.VmaProt,
    flags: kernel.MmapFlags,
    vmo_offset: u64,
    replace: bool,
};

const ProcessMapPrepareResult = struct {
    status: u64,
    request: ProcessMapRequest = undefined,
};

const ProcessMapInstallResult = struct {
    status: u64,
    mapped_va: u64 = 0,
};

fn prepareProcessMapRequest(
    vmo_fd: kernel.Fd,
    target_va: u64,
    size_bytes: u64,
    prot_bits: u64,
    vmo_offset: u64,
    map_flags_bits: u64,
    allow_anywhere: bool,
) ProcessMapPrepareResult {
    const anywhere = target_va == process_abi.process_map_anywhere_va;
    const replace = (map_flags_bits & process_abi.process_map_flag_replace) != 0;
    // Batch rollback only owns newly inserted mappings, never old targets.
    if (replace and (anywhere or !allow_anywhere)) return .{ .status = sc.syscall_err_invalid };
    if (anywhere and !allow_anywhere) return .{ .status = sc.syscall_err_invalid };
    if ((map_flags_bits & ~process_abi.process_map_known_flags_mask) != 0) return .{ .status = sc.syscall_err_invalid };
    if ((map_flags_bits & process_abi.process_map_flag_private) != 0 and
        (map_flags_bits & process_abi.process_map_flag_shared) != 0)
    {
        return .{ .status = sc.syscall_err_invalid };
    }
    if ((!anywhere and (target_va & 0xFFF) != 0) or (vmo_offset & 0xFFF) != 0) {
        kernel_log.write("process.map failed args\n");
        return .{ .status = sc.syscall_err_invalid };
    }
    if (size_bytes == 0) {
        kernel_log.write("process.map failed size\n");
        return .{ .status = sc.syscall_err_invalid };
    }
    const aligned_size = pageAlignUp(size_bytes) orelse {
        kernel_log.write("process.map failed align\n");
        return .{ .status = sc.syscall_err_invalid };
    };
    if (aligned_size / 4096 > kernel.max_vmo_logical_pages) {
        kernel_log.write("process.map failed too-large\n");
        return .{ .status = sc.syscall_err_alloc };
    }
    const prot = protFromBits(prot_bits) orelse {
        kernel_log.write("process.map failed prot\n");
        return .{ .status = sc.syscall_err_invalid };
    };
    const private_map = (map_flags_bits & process_abi.process_map_flag_private) != 0;
    const anonymous_map = (map_flags_bits & process_abi.process_map_flag_anonymous) != 0;
    const pkey: u4 = @intCast((map_flags_bits & process_abi.process_map_pkey_mask) >> process_abi.process_map_pkey_shift);
    if (anonymous_map and (!private_map or vmo_fd != 0 or vmo_offset != 0)) {
        return .{ .status = sc.syscall_err_invalid };
    }
    if (anonymous_map and !anywhere) {
        const end_va, const overflow = @addWithOverflow(target_va, aligned_size);
        if (overflow != 0 or target_va < boot_static.user_low_va or
            end_va > boot_static.user_top_va)
            return .{ .status = sc.syscall_err_invalid };
    }
    return .{
        .status = sc.syscall_ok,
        .request = .{
            .vmo_fd = vmo_fd,
            .target_va = target_va,
            .size_bytes = size_bytes,
            .aligned_size = aligned_size,
            // Both carry the key: an FD mapping derives its max_prot from
            // flags.pkey (maxProtForFdMapping), and a VMA is valid only while
            // prot.pkey == max_prot.pkey. Setting one of them fails the map.
            .prot = .{ .read = prot.read, .write = prot.write, .exec = prot.exec, .pkey = pkey },
            .flags = .{
                .fixed = true,
                .private = private_map,
                .shared = !private_map,
                .anonymous = anonymous_map,
                .pkey = pkey,
            },
            .vmo_offset = vmo_offset,
            .replace = replace,
        },
    };
}

fn installProcessMapLocked(
    state: *kernel.KernelState,
    proc: kernel.PrincipalId,
    free_list: *kernel.FreePageList,
    target_owner: kernel.PrincipalId,
    req: ProcessMapRequest,
) ProcessMapInstallResult {
    var target_va = req.target_va;
    if (req.replace) {
        if (state.rangeOverlapsPinnedUserObject(target_owner, target_va, req.aligned_size))
            return .{ .status = sc.syscall_err_invalid };
        const slots = user_vm.unmapPresentRemoteUserRegionSplitSlotsRequired(
            target_owner,
            target_va,
            @intCast(req.aligned_size),
        ) orelse return .{ .status = sc.syscall_err_map };
        if (!user_vm.prepareUserReservationSlots(target_owner, slots))
            return .{ .status = sc.syscall_err_alloc };
        var prepared = (if (req.flags.anonymous)
            state.prepareFixedAnonymousMmap(target_owner, target_va, req.aligned_size, req.prot, .{ .read = true, .write = true, .exec = true, .pkey = req.prot.pkey }, req.flags, free_list)
        else
            state.prepareFixedFdMmapIntoProcess(proc, req.vmo_fd, target_owner, target_va, req.aligned_size, req.prot, req.flags, req.vmo_offset, free_list)) catch |err|
            return .{ .status = switch (err) {
                kernel.KernelError.TableFull, kernel.KernelError.OutOfFreePages => sc.syscall_err_alloc,
                else => sc.syscall_err_invalid,
            } };
        defer state.discardFixedMmapPrepared(&prepared, free_list);
        // No fallible work after invalidation. The shared VMO's pages were
        // resolved during prepare; native faults lazily install the new PTEs.
        if (!user_vm.unmapPresentRemoteUserRegion(target_owner, target_va, @intCast(req.aligned_size))) unreachable;
        state.commitFixedMmapPrepared(&prepared, free_list);
        return .{ .status = sc.syscall_ok, .mapped_va = target_va };
    }
    const anywhere = target_va == process_abi.process_map_anywhere_va;
    if (anywhere) {
        target_va = state.findFreeUserMapVa(target_owner, req.aligned_size) catch |err| switch (err) {
            kernel.KernelError.TableFull => {
                kernel_log.write("process.map failed placement-full\n");
                return .{ .status = sc.syscall_err_alloc };
            },
            else => {
                kernel_log.write("process.map failed placement\n");
                return .{ .status = sc.syscall_err_map };
            },
        };
    } else if (!(state.userMapRangeIsFree(target_owner, target_va, req.aligned_size) catch false)) {
        kernel_log.write("process.map failed target-occupied\n");
        return .{ .status = sc.syscall_err_invalid };
    }

    if (req.flags.anonymous) {
        // The caller's process capability was checked for MAP_INTO. Like
        // local anonymous mmap, the reservation needs no eagerly backed VMO.
        _ = state.createAnonymousVmaWithPages(
            target_owner,
            target_va,
            req.aligned_size,
            req.prot,
            .{ .read = true, .write = true, .exec = true, .pkey = req.prot.pkey },
            req.flags,
            free_list,
        ) catch |err| return .{ .status = switch (err) {
            kernel.KernelError.TableFull, kernel.KernelError.OutOfFreePages => sc.syscall_err_alloc,
            else => sc.syscall_err_invalid,
        } };
        return .{ .status = sc.syscall_ok, .mapped_va = target_va };
    }

    _ = state.mmapFdIntoProcess(proc, req.vmo_fd, target_owner, target_va, req.aligned_size, req.prot, req.flags, req.vmo_offset) catch |err| switch (err) {
        kernel.KernelError.TableFull => {
            kernel_log.write("process.map failed vma-table-full\n");
            return .{ .status = sc.syscall_err_alloc };
        },
        else => {
            kernel_log.write("process.map failed vma-install\n");
            return .{ .status = sc.syscall_err_invalid };
        },
    };

    // Same non-inheritance rule as MMAP: fault installs PTEs without a
    // linear reservation. This also covers self PROCESS_MAP/BATCH admission.
    if (state.nativeVmoRefForFd(proc, req.vmo_fd)) |ref| {
        if (state.nativeVmoSlotConst(ref).?.kind == .thread_page)
            return .{ .status = sc.syscall_ok, .mapped_va = target_va };
    }

    if (req.flags.private and !req.flags.shared) {
        return .{ .status = sc.syscall_ok, .mapped_va = target_va };
    }
    if (!req.prot.read and !req.prot.write and !req.prot.exec) return .{ .status = sc.syscall_ok, .mapped_va = target_va };

    const page_count: usize = @intCast(req.aligned_size / 4096);
    const first = state.nativeVmaInitialMapping(target_owner, target_va) orelse {
        // Host rollback fixtures cannot execute the serial port I/O logger.
        if (!@import("builtin").is_test) kernel_log.write("process.map failed missing-page\n");
        state.munmapRangeWithFreeList(target_owner, target_va, req.aligned_size, free_list) catch {};
        return .{ .status = sc.syscall_err_map };
    };
    const pages = user_vm.InitialVmaPages{ .state = state, .principal = target_owner, .base = target_va, .prot = first.prot };
    const low_page_zero_map =
        !anywhere and
        target_va == 0 and
        req.aligned_size == 4096 and
        req.vmo_offset == 0 and
        req.prot.read and
        !req.prot.write and
        req.prot.exec;
    const map_ok = user_vm.mapTrustedUserPageSequence(target_owner, target_va, page_count, pages, user_vm.InitialVmaPages.at, first.prot, low_page_zero_map);
    if (!map_ok) {
        if (!@import("builtin").is_test) kernel_log.write("process.map failed map-paddrs\n");
        state.munmapRangeWithFreeList(target_owner, target_va, req.aligned_size, free_list) catch {};
        return .{ .status = sc.syscall_err_map };
    }
    return .{ .status = sc.syscall_ok, .mapped_va = target_va };
}

fn mapIntoProcess(
    state: *kernel.KernelState,
    proc: kernel.PrincipalId,
    free_list: *kernel.FreePageList,
    frame: *TrapFrame,
) u64 {
    const process_fd: kernel.Fd = @intCast(frame.rdi);
    const vmo_fd: kernel.Fd = @intCast(frame.rsi);
    const map_flags_bits = frame.r9 & process_abi.process_map_offset_low_bits;
    const vmo_offset = frame.r9 & ~process_abi.process_map_offset_low_bits;
    const prepared = prepareProcessMapRequest(vmo_fd, frame.rdx, frame.r10, frame.r8, vmo_offset, map_flags_bits, true);
    if (prepared.status != sc.syscall_ok) return prepared.status;

    const process = state.processObjectForFd(proc, process_fd, .{ .map_into = true }) orelse {
        kernel_log.write("process.map failed process-fd\n");
        return sc.syscall_err_invalid;
    };
    if (!processAddressSpaceAvailable(process.state)) {
        kernel_log.write("process.map failed process-state\n");
        return sc.syscall_err_invalid;
    }
    const target_owner: kernel.PrincipalId = @enumFromInt(process.principal_raw);
    if (!state.hasActivePrincipal(target_owner)) {
        kernel_log.write("process.map failed inactive-target\n");
        return sc.syscall_err_invalid;
    }
    if (!user_vm.lockVmTransactionPair(proc, target_owner)) return sc.syscall_err_invalid;
    defer user_vm.unlockVmTransactionPair(proc, target_owner);
    const installed = installProcessMapLocked(state, proc, free_list, target_owner, prepared.request);
    return if (installed.status == sc.syscall_ok) installed.mapped_va else installed.status;
}

fn unmapFromProcess(
    state: *kernel.KernelState,
    proc: kernel.PrincipalId,
    free_list: *kernel.FreePageList,
    frame: *TrapFrame,
) u64 {
    if (frame.rdi > std.math.maxInt(kernel.Fd) or frame.r10 != 0 or
        frame.rdx == 0 or (frame.rsi & 0xfff) != 0) return sc.syscall_err_invalid;
    const size = pageAlignUp(frame.rdx) orelse return sc.syscall_err_invalid;
    const process_fd: kernel.Fd = @intCast(frame.rdi);
    const process = state.processObjectForFd(proc, process_fd, .{ .map_into = true }) orelse return sc.syscall_err_invalid;
    if (!processAddressSpaceAvailable(process.state)) return sc.syscall_err_invalid;
    const target: kernel.PrincipalId = @enumFromInt(process.principal_raw);
    if (!state.hasActivePrincipal(target)) return sc.syscall_err_invalid;
    if (!user_vm.lockVmTransactionPair(proc, target)) return sc.syscall_err_invalid;
    defer user_vm.unlockVmTransactionPair(proc, target);
    if (state.rangeOverlapsPinnedUserObject(target, frame.rsi, size)) return sc.syscall_err_invalid;
    const slots = user_vm.unmapPresentRemoteUserRegionSplitSlotsRequired(
        target,
        frame.rsi,
        @intCast(size),
    ) orelse return sc.syscall_err_map;
    if (!user_vm.prepareUserReservationSlots(target, slots)) return sc.syscall_err_alloc;
    var prepared = state.prepareMunmapRangeWithFreeList(target, frame.rsi, size, free_list) catch |err| return switch (err) {
        kernel.KernelError.TableFull, kernel.KernelError.OutOfFreePages => sc.syscall_err_alloc,
        else => sc.syscall_err_invalid,
    };
    defer state.discardMunmapPrepared(&prepared, free_list);
    // The cross-CPU shootdown completes before VMO references are released.
    // No target user thread must run for this operation to make progress.
    if (!user_vm.unmapPresentRemoteUserRegion(target, frame.rsi, @intCast(size))) unreachable;
    state.commitMunmapPrepared(&prepared, free_list);
    return sc.syscall_ok;
}

fn readBatchEntryU64(bytes: []const u8, entry_index: usize, field_offset: u64) u64 {
    const offset = entry_index * process_map_batch_entry_size + @as(usize, @intCast(field_offset));
    return std.mem.readInt(u64, bytes[offset..][0..8], .little);
}

fn mapBatchIntoProcess(
    h: anytype,
    state: *kernel.KernelState,
    proc: kernel.PrincipalId,
    free_list: *kernel.FreePageList,
    frame: *TrapFrame,
) u64 {
    const process_fd: kernel.Fd = @intCast(frame.rdi);
    const entries_va = frame.rsi;
    const entry_count_u64 = frame.rdx;
    if (entries_va == 0 or entry_count_u64 == 0 or entry_count_u64 > process_abi.process_map_batch_max_entries) {
        return sc.syscall_err_invalid;
    }
    const entry_count: usize = @intCast(entry_count_u64);
    var bytes: [max_process_map_batch_entries * process_map_batch_entry_size]u8 = undefined;
    const bytes_len = entry_count * process_map_batch_entry_size;
    if (!h.copy_user_bytes_from_va(proc, entries_va, bytes[0..bytes_len])) return sc.syscall_err_invalid;

    var requests: [max_process_map_batch_entries]ProcessMapRequest = undefined;
    var i: usize = 0;
    while (i < entry_count) : (i += 1) {
        const vmo_fd_raw = readBatchEntryU64(bytes[0..bytes_len], i, process_abi.process_map_batch_entry_vmo_fd_offset);
        if (vmo_fd_raw > std.math.maxInt(kernel.Fd)) return sc.syscall_err_invalid;
        const prepared = prepareProcessMapRequest(
            @intCast(vmo_fd_raw),
            readBatchEntryU64(bytes[0..bytes_len], i, process_abi.process_map_batch_entry_target_va_offset),
            readBatchEntryU64(bytes[0..bytes_len], i, process_abi.process_map_batch_entry_size_offset),
            readBatchEntryU64(bytes[0..bytes_len], i, process_abi.process_map_batch_entry_prot_offset),
            readBatchEntryU64(bytes[0..bytes_len], i, process_abi.process_map_batch_entry_vmo_offset_offset),
            readBatchEntryU64(bytes[0..bytes_len], i, process_abi.process_map_batch_entry_flags_offset),
            false,
        );
        if (prepared.status != sc.syscall_ok) return prepared.status;
        requests[i] = prepared.request;
    }

    const process = state.processObjectForFd(proc, process_fd, .{ .map_into = true }) orelse return sc.syscall_err_invalid;
    if (!processAddressSpaceAvailable(process.state)) return sc.syscall_err_invalid;
    const target_owner: kernel.PrincipalId = @enumFromInt(process.principal_raw);
    if (!state.hasActivePrincipal(target_owner)) return sc.syscall_err_invalid;

    if (!user_vm.lockVmTransactionPair(proc, target_owner)) return sc.syscall_err_invalid;
    defer user_vm.unlockVmTransactionPair(proc, target_owner);
    var mapped_vas: [max_process_map_batch_entries]u64 = undefined;
    var mapped_sizes: [max_process_map_batch_entries]u64 = undefined;
    var mapped_has_user_pte: [max_process_map_batch_entries]bool = undefined;
    var mapped_count: usize = 0;
    i = 0;
    while (i < entry_count) : (i += 1) {
        const installed = installProcessMapLocked(state, proc, free_list, target_owner, requests[i]);
        if (installed.status != sc.syscall_ok) {
            while (mapped_count > 0) {
                mapped_count -= 1;
                if (mapped_has_user_pte[mapped_count]) {
                    _ = user_vm.unmapPresentUserLinearRegion(
                        target_owner,
                        mapped_vas[mapped_count],
                        @intCast(mapped_sizes[mapped_count]),
                    );
                }
                state.munmapRangeWithFreeList(target_owner, mapped_vas[mapped_count], mapped_sizes[mapped_count], free_list) catch {};
            }
            return installed.status;
        }
        mapped_vas[mapped_count] = installed.mapped_va;
        mapped_sizes[mapped_count] = requests[i].aligned_size;
        mapped_has_user_pte[mapped_count] = !requests[i].flags.private and
            (requests[i].prot.read or requests[i].prot.write or requests[i].prot.exec);
        mapped_count += 1;
    }
    return sc.syscall_ok;
}

fn execFromStagedProcess(
    h: anytype,
    state: *kernel.KernelState,
    proc: kernel.PrincipalId,
    frame: *TrapFrame,
) u64 {
    if (scheduler.liveThreadCount(proc) <= 1)
        return replaceExecImage(h, state, proc, frame, false);
    const drop = h.before_current_thread_leave orelse return sc.syscall_err_not_ready;
    const reacquire = h.reacquire_kernel_state_lock orelse return sc.syscall_err_not_ready;
    const caller: scheduler.ThreadAllocation = .{
        .index = scheduler.currentThread(),
        .generation = scheduler.currentThreadGeneration() orelse return sc.syscall_err_invalid,
    };
    const owner_generation = (state.processDescriptor(proc) orelse return sc.syscall_err_invalid).generation;
    const donor_fd: kernel.Fd = @intCast(frame.rdi);
    const donor = state.processObjectForFd(proc, donor_fd, .{ .kill = true, .set_context = true }) orelse return sc.syscall_err_invalid;
    const donor_generation = donor.generation;
    const donor_raw = donor.principal_raw;
    const thread_fd: kernel.Fd = @intCast(frame.rsi);
    const thread = state.threadObjectForFd(proc, thread_fd, .{ .set_context = true }) orelse return sc.syscall_err_invalid;
    const staged_index = thread.thread_index;
    const staged_generation = thread.thread_generation;
    if (!scheduler.tryBeginExecLifecycle(proc)) return sc.syscall_err_not_ready;
    var exec_gate_owned = true;
    defer if (exec_gate_owned) {
        scheduler.undoExecSiblingStops(proc);
        scheduler.endExecLifecycle();
    };
    while (true) {
        _ = scheduler.stopExecSiblings(proc, caller);
        drop.run(drop.context);
        scheduler.waitForRemotePrincipalQuiescence(proc);
        reacquire.run(reacquire.context);
        const pending = scheduler.takePrincipalLifecycleAction(proc);
        if (pending.action == .kill) {
            scheduler.endExecLifecycle();
            exec_gate_owned = false;
            exitProcessAfterTeardown(h, state, proc, .killed, pending.code, frame);
            return frame.rax;
        }
        if ((state.processDescriptor(proc) orelse return sc.syscall_err_invalid).generation != owner_generation or
            scheduler.currentThread() != caller.index or scheduler.currentThreadGeneration() != caller.generation)
            return sc.syscall_err_invalid;
        _ = scheduler.stopExecSiblings(proc, caller);
        if (!scheduler.principalRunningExcept(proc, scheduler.currentCpu())) break;
    }
    const checked = state.processObjectForFd(proc, donor_fd, .{ .kill = true, .set_context = true }) orelse return sc.syscall_err_invalid;
    const checked_thread = state.threadObjectForFd(proc, thread_fd, .{ .set_context = true }) orelse return sc.syscall_err_invalid;
    if (checked.principal_raw != donor_raw or checked.generation != donor_generation or
        checked_thread.thread_index != staged_index or checked_thread.thread_generation != staged_generation)
        return sc.syscall_err_invalid;
    return replaceExecImage(h, state, proc, frame, true);
}

fn replaceExecImage(
    h: anytype,
    state: *kernel.KernelState,
    proc: kernel.PrincipalId,
    frame: *TrapFrame,
    siblings_stopped: bool,
) u64 {
    const process_fd: kernel.Fd = @intCast(frame.rdi);
    const thread_fd: kernel.Fd = @intCast(frame.rsi);
    const flags = frame.rdx;
    if ((flags & ~process_abi.process_exec_from_known_flags_mask) != 0) return sc.syscall_err_invalid;
    const process = state.processObjectForFd(proc, process_fd, .{ .kill = true, .set_context = true }) orelse return sc.syscall_err_invalid;
    if (!processRunnable(process.state)) return sc.syscall_err_invalid;
    const staged_owner: kernel.PrincipalId = @enumFromInt(process.principal_raw);
    if (staged_owner == proc or !state.hasActivePrincipal(staged_owner)) return sc.syscall_err_invalid;
    // Exec replaces every VMA but retains non-CLOEXEC FDs.  Address-bound
    // MMIO/DMA objects cannot survive that replacement without stale VA/IOVA
    // identity, so reject until an explicit exec revocation contract exists.
    if (state.ownerHasPinnedUserObject(proc) or state.ownerHasPinnedUserObject(staged_owner)) {
        return sc.syscall_err_invalid;
    }

    const thread = state.threadObjectForFd(proc, thread_fd, .{ .set_context = true }) orelse return sc.syscall_err_invalid;
    if (!processRunnable(thread.state) or !threadObjectIsLive(thread)) return sc.syscall_err_invalid;
    if (thread.owner_principal_raw != process.principal_raw) return sc.syscall_err_invalid;
    // The new image runs under the staged process's gate. Reject a removal or
    // change here, before any sibling is released or VM state is replaced,
    // so a refused exec leaves the caller's image and gate intact.
    const exec_gate = pkru_gate.execResult(
        user_vm.syscallPkruGate(proc) orelse return sc.syscall_err_invalid,
        user_vm.syscallPkruGate(staged_owner) orelse return sc.syscall_err_invalid,
    ) orelse return sc.syscall_err_invalid;

    const image = scheduler.execImage(
        proc,
        staged_owner,
        @intCast(thread.thread_index),
        thread.thread_generation,
        siblings_stopped,
    ) orelse return sc.syscall_err_invalid;

    const prepared = prepare: {
        if (!user_vm.lockVmTransactionPair(staged_owner, proc)) return sc.syscall_err_map;
        defer user_vm.unlockVmTransactionPair(staged_owner, proc);
        break :prepare user_vm.prepareExecMetadata(staged_owner, proc) catch |err| return addressSpacePreparationStatus(err);
    };
    if (siblings_stopped) {
        const survivor = scheduler.currentThread();
        var start: usize = 0;
        while (scheduler.nextExecSibling(proc, survivor, start)) |sibling| {
            if (!scheduler.releaseThreadGeneration(sibling.index, sibling.generation, proc)) unreachable;
            kernel.persistent_wait.clearThread(state, proc, sibling.index, sibling.generation);
            state.markThreadObjectsExitedBySlot(sibling.index, sibling.generation, .killed, 0);
            start = sibling.index + 1;
        }
        _ = wakeTaskFdWaiters(h, state, proc);
        _ = scheduler.singleThreadExecImage(proc, staged_owner, @intCast(thread.thread_index), thread.thread_generation) orelse unreachable;
    }
    scheduler.detachPrincipalIpcBindings(proc);
    state.drainIpcCancellations(h.free_list);
    state.cancelFdWaitGroupsForOwner(proc);
    // All allocation and validation succeeded. Close token admission and drain
    // old-image F records before taking A for the no-fail VM replacement.
    scheduler.drainCurrentExecFutex(proc);
    const old_descriptor = state.processDescriptorSlotConst(@intFromEnum(proc)) orelse unreachable;
    @import("../pci.zig").releaseIntelOutputs(@intFromEnum(proc), old_descriptor.generation);
    {
        if (!user_vm.lockVmTransactionPair(staged_owner, proc)) unreachable;
        defer user_vm.unlockVmTransactionPair(staged_owner, proc);
        prepared.commit();
        // Publish the gate with the new image. Every sibling is released and
        // this thread is in the kernel, so no SYSCALL of the old image can
        // observe the new gate or the new image the old one.
        if (!user_vm.setSyscallPkruGateForExec(proc, exec_gate)) unreachable;
        // The destination page tables were replaced in place while retaining
        // the process PCID.  Flush that context on every CPU before returning
        // any old VMA backing page to the allocator.
        if (!user_copy.synchronizeUserMemoryForPrincipal(proc)) unreachable;
        transferStagedVmasForExec(state, h.free_list, proc, staged_owner);
    }

    cleanupProcess(h, state, staged_owner, .exited, 0);
    closeCloexecFdsWithWakes(h, state, proc) catch unreachable;
    if (!scheduler.installExecContextForCurrentThread(h.user_spaces, proc, image)) unreachable;
    frame.* = image.frame;
    return sc.syscall_ok;
}

// Caller holds the VM transaction pair and has already retired the destination
// context. Move the staged clear from cleanup to BEFORE the ownership handoff:
// a blocked thread is not proof that its old translations have been retired.
fn transferStagedVmasForExec(state: *kernel.KernelState, free_list: *kernel.FreePageList, proc: kernel.PrincipalId, staged_owner: kernel.PrincipalId) void {
    user_vm.clearUserAddressSpace(staged_owner);
    // Both roots have now retired their old translations. Single-thread
    // exec cannot wait for its own live thread to disappear; publication is
    // withdrawn in the no-fail PT commit and the current context is rebound
    // below before user return. Neither source nor destination page survives.
    if (user_vm.getUserSpace(proc)) |space| @import("../thread_identity.zig").retire(state, space, free_list);
    if (user_vm.getUserSpace(staged_owner)) |space| @import("../thread_identity.zig").retire(state, space, free_list);
    state.dropThreadIdentityVmasForExec(staged_owner, free_list);
    state.replaceVmaTableForExec(proc, staged_owner, free_list) catch unreachable;
}

pub const ExecTransferTest = if (@import("builtin").is_test) struct {
    pub const run = transferStagedVmasForExec;
} else struct {};

fn synchronizeProcessMemory(proc: kernel.PrincipalId, flags: u64) u64 {
    if ((flags & ~process_abi.process_memory_barrier_known_flags_mask) != 0) {
        return sc.syscall_err_invalid;
    }
    if (!user_copy.synchronizeUserMemoryForPrincipal(proc)) {
        return sc.syscall_err_not_ready;
    }
    return sc.syscall_ok;
}

fn exitCurrentThread(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, frame: *TrapFrame, code: u32) u64 {
    const exit_flags = frame.rdx;
    if ((exit_flags & ~process_abi.thread_exit_known_flags_mask) != 0) return sc.syscall_err_invalid;
    const clear_tid = (exit_flags & process_abi.thread_exit_flag_clear_tid) != 0;
    const current = scheduler.currentThread();
    const generation = scheduler.currentThreadGeneration() orelse {
        if (clear_tid) runtime.clearTidAndWake(h, proc, frame.rsi);
        exitProcessAfterTeardown(h, state, proc, .exited, code, frame);
        return frame.rax;
    };
    if (scheduler.liveThreadCount(proc) <= 1) {
        if (clear_tid) runtime.clearTidAndWake(h, proc, frame.rsi);
        exitProcessAfterTeardown(h, state, proc, .exited, code, frame);
        return frame.rax;
    }
    const PublishContext = ThreadExitPublishContext(@TypeOf(h));
    var publish_context = PublishContext{
        .handler = h,
        .state = state,
        .proc = proc,
        .user_va = frame.rsi,
        .clear_tid = clear_tid,
        .thread_index = current,
        .thread_generation = generation,
        .exit_code = code,
    };
    const publish_callback: scheduler.BeforeCurrentThreadLeaveCallback = .{
        .context = @ptrCast(&publish_context),
        .run = PublishContext.run,
    };
    if (!scheduler.exitCurrentThread(frame, sc.syscall_ok, h.before_current_thread_leave, publish_callback)) {
        exitProcessAfterTeardown(h, state, proc, .exited, code, frame);
    }
    return frame.rax;
}

pub fn dispatch(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, frame: *TrapFrame) ?u64 {
    return switch (frame.rax) {
        sc.syscall_process_create => createProcess(h, state, proc, frame),
        sc.syscall_process_kill => killProcess(h, state, proc, @intCast(frame.rdi), @truncate(frame.rsi), frame),
        sc.syscall_process_wait => waitProcess(h, state, proc, @intCast(frame.rdi), frame.rsi),
        sc.syscall_process_exit => blk: {
            exitProcessAfterTeardown(h, state, proc, .exited, @truncate(frame.rdi), frame);
            break :blk frame.rax;
        },
        sc.syscall_thread_create => createThread(h, state, proc, frame),
        sc.syscall_thread_start => startThread(state, proc, @intCast(frame.rdi)),
        sc.syscall_thread_context => controlThreadContext(h, state, proc, frame),
        sc.syscall_thread_kill => killThread(h, state, proc, @intCast(frame.rdi), @truncate(frame.rsi)),
        sc.syscall_thread_wait => waitThread(h, state, proc, @intCast(frame.rdi), frame.rsi),
        sc.syscall_thread_exit => exitCurrentThread(h, state, proc, frame, @truncate(frame.rdi)),
        sc.syscall_process_signal => signalProcess(h, state, proc, @intCast(frame.rdi), @truncate(frame.rsi), frame),
        sc.syscall_thread_signal => if (frame.rdi > std.math.maxInt(kernel.Fd) or frame.rsi > process_abi.signal_max)
            sc.syscall_err_invalid
        else
            signalThread(state, proc, @intCast(frame.rdi), @intCast(frame.rsi)),
        sc.syscall_process_signal_ctl => signalControl(h, proc, frame),
        sc.syscall_process_stop => stopProcess(h, state, proc, @intCast(frame.rdi), @truncate(frame.rsi), frame),
        sc.syscall_process_continue => continueProcess(state, proc, @intCast(frame.rdi), @truncate(frame.rsi)),
        sc.syscall_thread_set_fs_base => blk: {
            const fs_base = frame.rdi;
            if (fs_base != 0 and !user_vm.isUserCanonicalVa(fs_base)) break :blk sc.syscall_err_invalid;
            if (!scheduler.setCurrentFsBase(fs_base)) break :blk sc.syscall_err_not_ready;
            break :blk sc.syscall_ok;
        },
        sc.syscall_thread_set_gs_base => blk: {
            const gs_base = frame.rdi;
            if (gs_base != 0 and !user_vm.isUserCanonicalVa(gs_base)) break :blk sc.syscall_err_invalid;
            if (!scheduler.setCurrentGsBase(gs_base)) break :blk sc.syscall_err_not_ready;
            break :blk sc.syscall_ok;
        },
        sc.syscall_process_clone => cloneCurrentProcessForFork(scheduler, h, state, proc, frame),
        sc.syscall_process_map => mapIntoProcess(state, proc, h.free_list, frame),
        sc.syscall_process_map_batch => mapBatchIntoProcess(h, state, proc, h.free_list, frame),
        sc.syscall_process_unmap => unmapFromProcess(state, proc, h.free_list, frame),
        sc.syscall_process_exec_from => execFromStagedProcess(h, state, proc, frame),
        sc.syscall_process_memory_barrier => synchronizeProcessMemory(proc, frame.rdi),
        else => null,
    };
}

test "lifecycle admission rechecks process generation before resumed scan" {
    const Fixture = struct {
        var storage: [kernel.runtimeStorageBytes()]u8 align(4096) = undefined;
        state: *kernel.KernelState,
        owner: kernel.PrincipalId,
        replace: bool,
        reacquired: bool = false,
        fn drop(_: *anyopaque) void {}
        fn reacquire(pointer: *anyopaque) void {
            const self: *@This() = @ptrCast(@alignCast(pointer));
            self.reacquired = true;
            if (self.replace) {
                std.debug.assert(self.state.removeProcessDescriptor(self.owner));
                std.debug.assert(self.state.createProcessDescriptor("replacement lifecycle").? == self.owner);
            }
            const ctx = scheduler.threadContextMutable(9).?;
            ctx.* = .{ .id = 9, .generation = 9, .allocated = true, .ready = true, .owner_process = self.owner };
        }
    };
    scheduler.initializeStaticStorage();
    defer scheduler.initializeStaticStorage();
    try std.testing.expect(kernel.initRuntimeStorage(&Fixture.storage));
    const state = try std.testing.allocator.create(kernel.KernelState);
    defer std.testing.allocator.destroy(state);
    try state.initFromDetectedRegionsInPlace(1);
    const owner = state.createProcessDescriptor("lifecycle").?;
    const old_generation = state.processDescriptor(owner).?.generation;
    const ctx = scheduler.threadContextMutable(9).?;
    const saved = ctx.*;
    defer ctx.* = saved;
    var fixture = Fixture{ .state = state, .owner = owner, .replace = true };
    const callback = scheduler.BeforeCurrentThreadLeaveCallback;
    const hooks = .{
        .before_current_thread_leave = @as(?callback, .{ .context = &fixture, .run = Fixture.drop }),
        .reacquire_kernel_state_lock = @as(?callback, .{ .context = &fixture, .run = Fixture.reacquire }),
    };
    try std.testing.expect(!quiescePrincipalForLifecycle(hooks, state, owner, old_generation, false));
    try std.testing.expect(fixture.reacquired);
    try std.testing.expect(ctx.ready and !ctx.stopped);
    fixture.replace = false;
    fixture.reacquired = false;
    const generation = state.processDescriptor(owner).?.generation;
    try std.testing.expect(quiescePrincipalForLifecycle(hooks, state, owner, generation, false));
    try std.testing.expect(fixture.reacquired);
    try std.testing.expect(!ctx.ready and ctx.stopped);
}
