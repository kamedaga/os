const std = @import("std");
const kernel = @import("../kernel.zig");
const types = @import("types.zig");
const vmo = @import("vmo.zig");
const storage = @import("../memory/owned_storage.zig");
const retire = @import("../memory/discard_pages.zig");
const vm = @import("../memory/user_vm.zig");
const physical = @import("../memory/physical_access_test.zig");
const owner: types.PrincipalId = @enumFromInt(1);
const child: types.PrincipalId = @enumFromInt(2);
const base: u64 = 0x3a000000;
const p: u64 = 4096;
const prot: types.VmaProt = .{ .read = true, .write = true, .exec = true, .pkey = 2 };

// Real owned grants, with a single acquisition counter shared by pool bodies,
// backing radix nodes and rollback batches. Failed acquire transfers nothing.
// The fixture cap bounds bookkeeping only; every production allocation still
// runs through its ordinary allocator API and stores its original issuer.
const FailingAllocator = struct {
    const extent_limit = 128;
    slots: [extent_limit]?storage.MappedExtent = @splat(null),
    calls: usize = 0,
    fail_at: usize = 0,
    returns: usize = 0,
    live: usize = 0,
    reject_return: bool = false,
    fn interface(f: *@This()) storage.Allocator {
        return .{ .context = f, .acquire = acquire, .release = release };
    }
    fn acquire(context: *anyopaque, pages: usize) ?storage.MappedExtent {
        const f: *@This() = @ptrCast(@alignCast(context));
        f.calls += 1;
        if (f.calls == f.fail_at) return null;
        const slot = for (&f.slots) |*s| { if (s.* == null) break s; } else @panic("G2 allocation fixture slots exhausted");
        const memory = std.testing.allocator.alignedAlloc(u8, .fromByteUnits(4096), pages * 4096) catch return null;
        const mapped: storage.MappedExtent = .{ .allocation = .{ .physical = .fromInt(@intFromPtr(memory.ptr)), .pages = pages, .region_id = 0x4732 }, .bytes = memory };
        slot.* = mapped;
        f.live += 1;
        return mapped;
    }
    fn release(context: *anyopaque, extent: storage.PhysicalExtent) bool {
        const f: *@This() = @ptrCast(@alignCast(context));
        f.returns += 1;
        if (f.reject_return) return false;
        for (&f.slots) |*slot| {
            const mapped = slot.* orelse continue;
            if (mapped.allocation.physical.toInt() != extent.physical.toInt()) continue;
            std.debug.assert(mapped.allocation.pages == extent.pages and extent.region_id == 0x4732);
            std.testing.allocator.free(mapped.bytes);
            slot.* = null;
            f.live -= 1;
            return true;
        }
        @panic("G2 duplicate/fabricated metadata return");
    }
    fn deinit(f: *@This()) void {
        std.debug.assert(f.live == 0);
        for (f.slots) |s| std.debug.assert(s == null);
    }
};
fn bytes(pa: u64) []u8 { return physical.slice(u8, pa, p).?; }
fn pattern(pa: u64, byte: u8) !void { for (bytes(pa)) |found| try std.testing.expectEqual(byte, found); }
fn entry(state: *kernel.KernelState, who: types.PrincipalId) *types.VmaEntry { return state.getVmaTable(who).?.entryForVa(base).?; }
fn queueCensus() struct { records: usize, owned: usize } {
    var result: @TypeOf(queueCensus()) = .{ .records = 0, .owned = 0 };
    var cursor = retire.global.head;
    while (cursor) |batch| : (cursor = batch.next) {
        result.records += 1;
        result.owned += @popCount(batch.owned);
    }
    return result;
}
// Every fault plan has been consumed or discarded before these callbacks.
// No borrowed source PA crosses this boundary; detached batches own their PA
// and metadata independently, and K keeps the serial fixture's state alive.
fn reclaimOutsideVm() usize {
    vm.unlockVmTransactionPair(owner, child);
    const returned = retire.global.reclaim();
    types.backing_index.reclaimDeferred();
    if (!vm.lockVmTransactionPair(owner, child)) @panic("G2 fixture lost AS pair");
    return returned;
}
fn resetPoolsOutsideVm(state: *kernel.KernelState, reset_vmo: bool) void {
    vm.unlockVmTransactionPair(owner, child);
    state.native_cow_tables.deinit();
    if (reset_vmo) state.native_vmos.deinit();
    types.backing_index.reclaimDeferred();
    if (!vm.lockVmTransactionPair(owner, child)) @panic("G2 fixture lost AS pair");
}

fn setup(state: *kernel.KernelState, fl: *types.FreePageList, shared: bool) !types.NativeVmoRef {
    const ref = try state.createAnonymousVmaWithPages(owner, base, 3 * p, prot, prot, .{ .private = true, .anonymous = true, .pkey = 2 }, fl);
    // Keep nonzero old data resident: zero refault must leave this owner intact.
    for (0..3) |i| {
        const pa = (try state.allocPhysicalPage(fl)).paddr;
        @memset(bytes(pa), @as(u8, @intCast(0x40 + i)));
        try state.installNativeVmoPages(ref, i, &.{pa}, fl);
    }
    const e = entry(state, owner);
    e.private_zero_base = true; // fixture-only state constructor; no syscall.
    if (shared) {
        for ([_]usize{ 0, 2 }) |i| {
            var loan = try vmo.allocatePrivateZeroLoan(state, fl);
            var installed = false;
            defer loan.finish(installed);
            @memset(bytes(loan.paddr), @as(u8, @intCast(0x80 + i)));
            const pa = try vmo.installPrivateZeroPage(state, e, base + i * p, loan.paddr, fl);
            installed = pa == loan.paddr;
        }
        _ = reclaimOutsideVm();
        try state.cloneVmaTableForFork(owner, child);
        state.markForkCowVmasCommitted(owner);
    }
    _ = reclaimOutsideVm();
    return ref;
}
fn finishCase(state: *kernel.KernelState, fl: *types.FreePageList) void {
    state.releasePrincipalNativeMemory(owner, fl);
    state.releasePrincipalNativeMemory(child, fl);
    _ = reclaimOutsideVm();
    vm.unlockVmTransactionPair(owner, child);
    state.drainPendingDataReturns();
    types.backing_index.reclaimDeferred();
    if (!vm.lockVmTransactionPair(owner, child)) @panic("G2 fixture lost AS pair");
}

fn acquisitionSweep(state: *kernel.KernelState, fl: *types.FreePageList, exec: bool, shared: bool, immutable: bool, write: bool) !void {
    var acquisitions: usize = 0;
    var completed = false;
    for (1..129) |nth| {
        const ref = try setup(state, fl, shared);
        if (immutable) {
            entry(state, owner).prot.write = false;
            entry(state, owner).max_prot.write = false;
            if (shared) {
                entry(state, child).prot.write = false;
                entry(state, child).max_prot.write = false;
            }
        }
        const original = entry(state, owner).*;
        const sibling = if (shared) entry(state, child).* else types.VmaEntry{};
        const before_pa = fl.pageCount();
        const before_tables = state.native_cow_tables.live;
        const before_vmos = state.native_vmos.live;
        const before_vmo_refs = state.nativeVmoSlotConst(ref).?.ref_count;
        const old_pool_allocator = state.pool_allocator;
        const old_backing_allocator = types.backing_index.test_allocator;
        const old_loan_allocator = vmo.test_private_zero_allocator;
        var allocator: FailingAllocator = .{ .fail_at = nth };
        defer allocator.deinit();
        state.pool_allocator = allocator.interface();
        types.backing_index.test_allocator = allocator.interface();
        vmo.test_private_zero_allocator = allocator.interface();
        const va = if (write) base else base + p;
        const plan = state.prepareNativeVmaFaultMapping(owner, va, false, exec);
        if (!write) try std.testing.expectEqual(types.NativeVmaPrepareKind.allocate_zero, plan.kind);
        const result = if (write)
            vmo.resolvePrivateZeroFaultLocked(state, owner, va, true, false, fl)
        else
            state.commitFreshNativeVmaFaultMapping(owner, plan, fl);
        if (result) |mapping| {
            completed = true;
            acquisitions = allocator.calls;
            try std.testing.expect(nth > allocator.calls);
            try pattern(mapping.paddr, if (write) 0x80 else 0);
            try std.testing.expectEqual(@as(usize, if (write) 2 else if (shared) 3 else 1), before_pa - fl.pageCount());
            try std.testing.expectEqual(before_tables + 1, state.native_cow_tables.live);
            if (shared) {
                const current = entry(state, owner);
                try std.testing.expect(!std.meta.eql(current.cow_table, original.cow_table));
                for ([_]usize{ 0, 2 }) |i| {
                    const old_pa = state.entryDirtyPagePaddr(&original, base + i * p).?;
                    const new_pa = state.entryDirtyPagePaddr(current, base + i * p).?;
                    try std.testing.expect(old_pa != new_pa);
                    try pattern(old_pa, @intCast(0x80 + i));
                    try pattern(new_pa, @intCast(0x80 + i));
                }
            }
        } else |err| {
            if (write) try std.testing.expectEqual(error.OutOfFreePages, err) else try std.testing.expectEqual(error.OutOfMemory, err);
            try std.testing.expect(allocator.calls >= nth);
            try std.testing.expect(std.meta.eql(original, entry(state, owner).*));
            try std.testing.expectEqual(before_tables, state.native_cow_tables.live);
            const census = queueCensus();
            // Every withdrawn page not already back in PMM has one owned bit.
            try std.testing.expectEqual(census.owned, before_pa - fl.pageCount());
        }
        if (shared) {
            try std.testing.expect(std.meta.eql(sibling, entry(state, child).*));
            try std.testing.expectEqual(@as(u32, if (completed) 1 else 2), state.nativeCowTableSlotConst(original.cow_table).?.ref_count);
        }
        try std.testing.expectEqual(before_vmos, state.native_vmos.live);
        try std.testing.expectEqual(before_vmo_refs, state.nativeVmoSlotConst(ref).?.ref_count);
        for (0..3) |i| try pattern(state.nativeVmoPagePaddr(ref, i).?, @intCast(0x40 + i));
        _ = reclaimOutsideVm();
        try std.testing.expectEqual(@as(usize, 0), queueCensus().records);
        if (!completed) try std.testing.expectEqual(before_pa, fl.pageCount());
        try kernel.ReferenceCheck.check(state);
        finishCase(state, fl);
        // Fresh pool capacity on the next attempt makes N count the same
        // complete acquisition sequence instead of merely its untested suffix.
        try std.testing.expectEqual(@as(usize, 0), state.native_cow_tables.live);
        resetPoolsOutsideVm(state, false);
        state.pool_allocator = old_pool_allocator;
        types.backing_index.test_allocator = old_backing_allocator;
        vmo.test_private_zero_allocator = old_loan_allocator;
        try std.testing.expectEqual(@as(usize, 0), allocator.live);
        if (completed) break;
    }
    try std.testing.expect(completed and acquisitions >= 3);
    std.debug.print("G2 fault allocator sweep: exec={} shared={} immutable={} write={} acquisitions={} all nth failures rollback PA/table/VMOrefs/queue/metadata\n", .{ exec, shared, immutable, write, acquisitions });
}

fn growthSweep(state: *kernel.KernelState, fl: *types.FreePageList) !void {
    var completed = false;
    var acquisitions: usize = 0;
    for (1..129) |nth| {
        const ref = try setup(state, fl, true);
        const original = entry(state, owner).*;
        const sibling = entry(state, child).*;
        const before_pa = fl.pageCount();
        const before_vmos = state.native_vmos.live;
        const before_tables = state.native_cow_tables.live;
        const before_refs = state.nativeVmoSlotConst(ref).?.ref_count;
        var allocator: FailingAllocator = .{ .fail_at = nth };
        defer allocator.deinit();
        const pool = state.pool_allocator;
        const backing = types.backing_index.test_allocator;
        const loan_issuer = vmo.test_private_zero_allocator;
        state.pool_allocator = allocator.interface();
        types.backing_index.test_allocator = allocator.interface();
        vmo.test_private_zero_allocator = allocator.interface();
        if (state.prepareMremapWithFreeList(owner, base, 3 * p, 5 * p, base + 0x100000, true, false, fl)) |value| {
            var draft = value;
            completed = true;
            acquisitions = allocator.calls;
            try std.testing.expect(nth > allocator.calls);
            try std.testing.expect(!draft.destination.private_zero_base and !draft.destination.flags.fork_cow and draft.destination.cow_table.isNull());
            for (0..5) |i| {
                const pa = state.nativeVmoPagePaddr(draft.destination.vmo, i);
                if (i == 0 or i == 2) try pattern(pa.?, @intCast(0x80 + i)) else try std.testing.expect(pa == null);
            }
            try std.testing.expectEqual(before_vmos + 1, state.native_vmos.live);
            state.discardMremapPrepared(&draft, fl);
        } else |err| {
            try std.testing.expectEqual(error.OutOfFreePages, err);
            try std.testing.expect(allocator.calls >= nth);
        }
        try std.testing.expect(std.meta.eql(original, entry(state, owner).*));
        try std.testing.expect(std.meta.eql(sibling, entry(state, child).*));
        try std.testing.expectEqual(before_refs, state.nativeVmoSlotConst(ref).?.ref_count);
        try std.testing.expectEqual(before_tables, state.native_cow_tables.live);
        try std.testing.expectEqual(before_vmos, state.native_vmos.live);
        try std.testing.expectEqual(queueCensus().owned, before_pa - fl.pageCount());
        for (0..3) |i| try pattern(state.nativeVmoPagePaddr(ref, i).?, @intCast(0x40 + i));
        for ([_]usize{ 0, 2 }) |i| try pattern(state.entryDirtyPagePaddr(&original, base + i * p).?, @intCast(0x80 + i));
        _ = reclaimOutsideVm();
        try std.testing.expectEqual(before_pa, fl.pageCount());
        try kernel.ReferenceCheck.check(state);
        finishCase(state, fl);
        try std.testing.expectEqual(@as(usize, 0), state.native_vmos.live);
        resetPoolsOutsideVm(state, true);
        state.pool_allocator = pool;
        types.backing_index.test_allocator = backing;
        vmo.test_private_zero_allocator = loan_issuer;
        try std.testing.expectEqual(@as(usize, 0), allocator.live);
        if (completed) break;
    }
    try std.testing.expect(completed and acquisitions >= 3);
    std.debug.print("G2 growth allocator sweep: acquisitions={} all nth failures preserve source and sibling, normalized draft copies only owned contents\n", .{acquisitions});
}

var zero_failure_hold: ?kernel.DmaRetentionTestHold = null;
fn failZeroAndQuarantine(pa: u64) bool {
    zero_failure_hold = kernel.DmaRetentionTestHold.init(pa, 1) catch @panic("G2 quarantine fixture");
    return false;
}
fn rejectedReturns(state: *kernel.KernelState, fl: *types.FreePageList) !void {
    var allocator: FailingAllocator = .{};
    defer allocator.deinit();
    const old = vmo.test_private_zero_allocator;
    vmo.test_private_zero_allocator = allocator.interface();
    defer vmo.test_private_zero_allocator = old;
    const count = fl.pageCount();
    var loan = try vmo.allocatePrivateZeroLoan(state, fl);
    const candidate = loan.paddr;
    var hold = try kernel.DmaRetentionTestHold.init(candidate, 1);
    defer hold.end();
    loan.finish(false);
    try std.testing.expectEqual(@as(usize, 1), queueCensus().owned);
    try std.testing.expectEqual(@as(usize, 0), reclaimOutsideVm());
    try std.testing.expectEqual(count - 1, fl.pageCount());
    try std.testing.expectEqual(@as(usize, 1), allocator.live);
    hold.end();
    try std.testing.expectEqual(@as(usize, 2), reclaimOutsideVm());
    try std.testing.expectEqual(count, fl.pageCount());
    try std.testing.expectEqual(@as(usize, 0), reclaimOutsideVm());
    try std.testing.expectEqual(@as(usize, 0), allocator.live);

    // A zeroing callback failure occurs after raw PA acquisition. Its durable
    // loan must already exist, even if the callback also makes PMM reject it.
    const old_zero = state.zero_physical_page_hook;
    state.zero_physical_page_hook = failZeroAndQuarantine;
    try std.testing.expectError(error.InvalidState, vmo.allocatePrivateZeroLoan(state, fl));
    state.zero_physical_page_hook = old_zero;
    try std.testing.expectEqual(@as(usize, 1), queueCensus().owned);
    try std.testing.expectEqual(@as(usize, 0), reclaimOutsideVm());
    zero_failure_hold.?.end();
    zero_failure_hold = null;
    try std.testing.expectEqual(@as(usize, 2), reclaimOutsideVm());
    try std.testing.expectEqual(count, fl.pageCount());
    try std.testing.expectEqual(@as(usize, 0), allocator.live);

    // A failed PA acquisition owns metadata but no data; the queue must not
    // attempt a bogus PA=0 return. Metadata refusal keeps its exact grant.
    var empty: types.FreePageList = .{};
    try std.testing.expectError(error.OutOfFreePages, vmo.allocatePrivateZeroLoan(state, &empty));
    try std.testing.expectEqual(@as(usize, 0), queueCensus().owned);
    allocator.reject_return = true;
    try std.testing.expectEqual(@as(usize, 0), reclaimOutsideVm());
    try std.testing.expectEqual(@as(usize, 1), queueCensus().records);
    try std.testing.expectEqual(@as(usize, 1), allocator.live);
    allocator.reject_return = false;
    try std.testing.expectEqual(@as(usize, 1), reclaimOutsideVm());
    try std.testing.expectEqual(@as(usize, 0), allocator.live);
    std.debug.print("G2 zero loan: PA refusal, zeroing failure, candidate OOM and metadata refusal preserve unique owners; retries once\n", .{});
}

pub fn run(state: *kernel.KernelState, fl: *types.FreePageList) !void {
    try std.testing.expect(vm.lockVmTransactionPair(owner, child));
    defer vm.unlockVmTransactionPair(owner, child);
    const old_strict = vm.test_require_fault_exclusion;
    vm.test_require_fault_exclusion = true;
    defer vm.test_require_fault_exclusion = old_strict;
    try std.testing.expectEqual(@as(usize, 0), state.native_cow_tables.live);
    try std.testing.expect(retire.global.head == null);
    for ([_]bool{ false, true }) |immutable| {
        for ([_]bool{ false, true }) |exec| {
            for ([_]bool{ false, true }) |shared| try acquisitionSweep(state, fl, exec, shared, immutable, false);
        }
    }
    try acquisitionSweep(state, fl, false, true, false, true);
    try growthSweep(state, fl);
    try rejectedReturns(state, fl);
    try std.testing.expect(retire.global.head == null);
}
