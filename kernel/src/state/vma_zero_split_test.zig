const std = @import("std");
const types = @import("types.zig");
const split = @import("vma_zero_split.zig");
const storage = @import("../memory/owned_storage.zig");
const retire = @import("../memory/discard_pages.zig");
const KernelState = @import("../kernel.zig").KernelState;
const owner: types.PrincipalId = @enumFromInt(1);
const base: u64 = 0x38000000;
const p: u64 = 4096;
const prot: types.VmaProt = .{ .read = true, .write = true, .exec = true, .pkey = 3 };
const Ack = struct {
    count: usize = 0,
    allow: bool = true,
    fn run(c: *@This(), _: u64, _: u64) bool { c.count += 1; return c.allow; }
};
fn mapped(state: *KernelState, fl: *types.FreePageList, pages: usize) !types.NativeVmoRef {
    return state.createAnonymousVmaWithPages(owner, base, pages * p, prot, prot, .{ .private = true, .anonymous = true, .pkey = 3 }, fl);
}
fn checkSlice(state: *KernelState, start: u64, size: u64, offset: u64, cow_offset: u32, zero: bool) !void {
    const entry = state.getVmaTable(owner).?.entryForVa(start).?;
    try std.testing.expectEqual(start, entry.start_va);
    try std.testing.expectEqual(size, entry.size_bytes);
    try std.testing.expectEqual(offset, entry.vmo_offset);
    try std.testing.expectEqual(cow_offset, entry.cow_page_offset);
    try std.testing.expectEqual(zero, entry.private_zero_base);
    try std.testing.expectEqual(prot, entry.prot);
    try std.testing.expectEqual(prot, entry.max_prot);
    const pair = entry.references.?;
    try std.testing.expectEqual(start, pair.vmo.range.start);
    try std.testing.expectEqual(size, pair.vmo.range.size);
    try std.testing.expectEqual(offset, pair.vmo.range.offset);
    if (!entry.cow_table.isNull()) try std.testing.expectEqual(@as(u64, cow_offset) * p, pair.cow.range.offset);
}

// Every ordinary operation is forwarded to the real KernelState. The only
// replacement is a failing retain boundary, so rollback checks cover the real
// slot/index/reference transaction rather than a second split implementation.
const RetainFailure = struct {
    state: *KernelState,
    nth: usize,
    calls: usize = 0,
    fn fail(f: *@This()) bool { f.calls += 1; return f.calls == f.nth; }
    pub fn getVmaTable(f: *@This(), who: types.PrincipalId) ?*types.VmaTable { return f.state.getVmaTable(who); }
    pub fn nativeVmoSlotConst(f: *@This(), ref: types.NativeVmoRef) ?*const types.NativeVmoSlot { return f.state.nativeVmoSlotConst(ref); }
    pub fn nativeCowTableSlotConst(f: *@This(), ref: types.NativeCowTableRef) ?*const types.NativeCowTableSlot { return f.state.nativeCowTableSlotConst(ref); }
    pub fn retainNativeVmo(f: *@This(), ref: types.NativeVmoRef) types.KernelError!void {
        if (f.fail()) return error.OutOfFreePages;
        return f.state.retainNativeVmo(ref);
    }
    pub fn releaseNativeVmo(f: *@This(), ref: types.NativeVmoRef) void { f.state.releaseNativeVmo(ref); }
    pub fn releaseNativeVmoWithFreeList(f: *@This(), ref: types.NativeVmoRef, fl: *types.FreePageList) void { f.state.releaseNativeVmoWithFreeList(ref, fl); }
    pub fn retainNativeCowTable(f: *@This(), ref: types.NativeCowTableRef) types.KernelError!void {
        if (f.fail()) return error.OutOfFreePages;
        return f.state.retainNativeCowTable(ref);
    }
    pub fn releaseNativeCowTable(f: *@This(), ref: types.NativeCowTableRef, fl: *types.FreePageList) void { f.state.releaseNativeCowTable(ref, fl); }
};

const AllocationFailure = struct {
    upstream: storage.Allocator,
    nth: usize,
    calls: usize = 0,
    live: usize = 0,
    fn interface(f: *@This()) storage.Allocator {
        return .{ .context = f, .acquire = acquire, .release = release, .release_mapped = releaseMapped };
    }
    fn acquire(context: *anyopaque, pages: usize) ?storage.MappedExtent {
        const f: *@This() = @ptrCast(@alignCast(context));
        f.calls += 1;
        if (f.calls == f.nth) return null;
        const result = f.upstream.acquire(f.upstream.context, pages) orelse return null;
        f.live += 1;
        return result;
    }
    fn release(context: *anyopaque, extent: storage.PhysicalExtent) bool {
        const f: *@This() = @ptrCast(@alignCast(context));
        const ok = f.upstream.release(f.upstream.context, extent);
        if (ok) f.live -= 1;
        return ok;
    }
    fn releaseMapped(context: *anyopaque, extent: storage.MappedExtent) bool {
        const f: *@This() = @ptrCast(@alignCast(context));
        const ok = if (f.upstream.release_mapped) |give| give(f.upstream.context, extent) else f.upstream.release(f.upstream.context, extent.allocation);
        if (ok) f.live -= 1;
        return ok;
    }
};

fn allocationSweep(state: *KernelState, fl: *types.FreePageList) !void {
    var queue: retire.Queue = .{};
    var reached: usize = 0;
    var success = false;
    // Filling all three slot-table block boundaries forces the split to
    // reserve active-index, reference-body and entry-body storage. Count only
    // acquisitions within prepare, then fail each real allocation in turn.
    for (1..65) |nth| {
        for (0..64) |i| {
            _ = try state.createAnonymousVmaWithPages(owner, base + i * 8 * p, 3 * p, prot, prot, .{ .private = true, .anonymous = true }, fl);
        }
        const table = state.getVmaTable(owner).?;
        const original = table.entryForVa(base).?.*;
        const upstream = table.allocator.?;
        var fault: AllocationFailure = .{ .upstream = upstream, .nth = nth };
        table.allocator = fault.interface();
        if (split.prepare(state, owner, base + p, p, fl, fault.interface(), &queue)) |value| {
            var draft = value;
            success = true;
            reached = fault.calls;
            draft.discard(state, fl, &queue);
        } else |err| {
            try std.testing.expectEqual(error.OutOfFreePages, err);
            try std.testing.expect(fault.calls >= nth);
        }
        try std.testing.expectEqual(@as(usize, 64), table.active_count);
        try std.testing.expect(std.meta.eql(original, table.entryForVa(base).?.*));
        for (0..64) |i| {
            const entry = table.entryForVa(base + i * 8 * p).?;
            try std.testing.expect(!entry.private_zero_base);
            try std.testing.expectEqual(@as(u32, 1), state.nativeVmoSlotConst(entry.vmo).?.ref_count);
        }
        _ = queue.reclaim();
        table.allocator = upstream;
        // Newly prepared reusable capacity may remain after rollback, but its
        // exact original issuer must survive until table teardown returns it.
        state.releasePrincipalNativeMemory(owner, fl);
        try std.testing.expectEqual(@as(usize, 0), fault.live);
        if (success) break;
    }
    try std.testing.expect(success and reached > 3);
    std.debug.print("G2 split allocator sweep: prepare acquisitions={} every nth failure rolled back\n", .{reached});
}

pub fn run(state: *KernelState, fl: *types.FreePageList) !void {
    var issuer: storage.TestAllocator = .{};
    defer issuer.deinit();
    var queue: retire.Queue = .{};
    defer std.debug.assert(queue.head == null);
    // Single-page/full, leading, trailing, middle and one-page middle cuts.
    for ([_][3]usize{ .{ 1, 0, 1 }, .{ 4, 0, 1 }, .{ 4, 3, 1 }, .{ 5, 1, 3 }, .{ 5, 2, 1 } }) |cut| {
        const ref = try mapped(state, fl, cut[0] + 2);
        const table = state.getVmaTable(owner).?;
        const original = table.entryForVa(base).?;
        // Deliberately distinguish VMO and COW slice offsets.
        original.size_bytes = cut[0] * p;
        original.vmo_offset = 2 * p;
        const cow = try state.createNativeCowTable(@intCast(cut[0] + 7), fl);
        try state.retainNativeCowTable(cow);
        original.cow_table = cow;
        original.cow_page_offset = 7;
        state.refreshVmaReferences(original);
        const pa_before = fl.pageCount();
        const tables_before = state.native_cow_tables.live;
        const vmos_before = state.native_vmos.live;
        const old_vmo_refs = state.nativeVmoSlotConst(ref).?.ref_count;
        const old_cow_refs = state.nativeCowTableSlotConst(cow).?.ref_count;
        var plan = try split.prepare(state, owner, base + cut[1] * p, cut[2] * p, fl, issuer.interface(), &queue);
        try std.testing.expectEqual(@as(usize, 1), table.active_count);
        try std.testing.expect(!original.private_zero_base);
        try std.testing.expectEqual(tables_before, state.native_cow_tables.live);
        try std.testing.expectEqual(vmos_before, state.native_vmos.live);
        try std.testing.expectEqual(pa_before, fl.pageCount());
        var ack: Ack = .{};
        try plan.publish(state, fl, &ack, Ack.run);
        try std.testing.expectEqual(@as(usize, 1), ack.count);
        const target = base + cut[1] * p;
        if (cut[1] != 0) try checkSlice(state, base, cut[1] * p, 2 * p, 7, false);
        try checkSlice(state, target, cut[2] * p, (2 + cut[1]) * p, 0, true);
        try std.testing.expect(table.entryForVa(target).?.cow_table.isNull());
        if (cut[1] + cut[2] < cut[0]) try checkSlice(state, target + cut[2] * p, (cut[0] - cut[1] - cut[2]) * p, (2 + cut[1] + cut[2]) * p, @intCast(7 + cut[1] + cut[2]), false);
        const fragments = 1 + @as(usize, @intFromBool(cut[1] != 0)) + @as(usize, @intFromBool(cut[1] + cut[2] < cut[0]));
        try std.testing.expectEqual(old_vmo_refs + @as(u32, @intCast(fragments)) - 1, state.nativeVmoSlotConst(ref).?.ref_count);
        if (fragments > 1) try std.testing.expectEqual(old_cow_refs + @as(u32, @intCast(fragments)) - 2, state.nativeCowTableSlotConst(cow).?.ref_count);
        try @import("../kernel.zig").ReferenceCheck.check(state);
        plan.discard(state, fl, &queue);
        _ = queue.reclaim();
        try std.testing.expectEqual(@as(usize, 0), issuer.active());
        state.releasePrincipalNativeMemory(owner, fl);
    }
    // Repeated zeroing must preserve the baseline of untouched fragments too.
    _ = try mapped(state, fl, 5);
    var all_zero = try split.prepare(state, owner, base, 5 * p, fl, issuer.interface(), &queue);
    var zero_ack: Ack = .{};
    try all_zero.publish(state, fl, &zero_ack, Ack.run);
    all_zero.discard(state, fl, &queue);
    _ = queue.reclaim();
    var zero_middle = try split.prepare(state, owner, base + p, 3 * p, fl, issuer.interface(), &queue);
    try zero_middle.publish(state, fl, &zero_ack, Ack.run);
    for (0..5) |i| try std.testing.expect(state.getVmaTable(owner).?.entryForVa(base + i * p).?.private_zero_base);
    try @import("../kernel.zig").ReferenceCheck.check(state);
    zero_middle.discard(state, fl, &queue);
    _ = queue.reclaim();
    state.releasePrincipalNativeMemory(owner, fl);

    // An already split range: zero only the target prefix/suffix within three
    // originals, preserving every original VMO and COW offset independently.
    const ref = try mapped(state, fl, 9);
    _ = ref;
    try state.setVmaProtRange(owner, base + 3 * p, 3 * p, .{ .read = true, .pkey = 3 });
    const table = state.getVmaTable(owner).?;
    try std.testing.expectEqual(@as(usize, 3), table.active_count);
    var across = try split.prepare(state, owner, base + p, 7 * p, fl, issuer.interface(), &queue);
    var ack: Ack = .{};
    try across.publish(state, fl, &ack, Ack.run);
    try std.testing.expectEqual(@as(usize, 5), table.active_count);
    for (1..8) |i| try std.testing.expect(table.entryForVa(base + i * p).?.private_zero_base);
    try std.testing.expect(!table.entryForVa(base).?.private_zero_base);
    try std.testing.expect(!table.entryForVa(base + 8 * p).?.private_zero_base);
    try std.testing.expectEqual(types.VmaProt{ .read = true, .pkey = 3 }, table.entryForVa(base + 3 * p).?.prot);
    across.discard(state, fl, &queue);
    _ = queue.reclaim();
    state.releasePrincipalNativeMemory(owner, fl);

    // Nth metadata allocation failure reaches every affected original. A
    // failure in the third record must leave the first two entirely private.
    for (1..5) |nth| {
        const r = try mapped(state, fl, 9);
        try state.setVmaProtRange(owner, base + 3 * p, 3 * p, .{ .read = true, .pkey = 3 });
        const t = state.getVmaTable(owner).?;
        const refs = state.nativeVmoSlotConst(r).?.ref_count;
        const calls = issuer.calls;
        issuer.fail_at = calls + nth;
        if (split.prepare(state, owner, base + p, 7 * p, fl, issuer.interface(), &queue)) |value| {
            var draft = value;
            try std.testing.expect(nth > 3);
            draft.discard(state, fl, &queue);
        } else |err| {
            try std.testing.expectEqual(error.OutOfFreePages, err);
            try std.testing.expect(nth <= 3);
        }
        issuer.fail_at = 0;
        try std.testing.expectEqual(@as(usize, 3), t.active_count);
        for (0..9) |i| try std.testing.expect(!t.entryForVa(base + i * p).?.private_zero_base);
        try std.testing.expectEqual(refs, state.nativeVmoSlotConst(r).?.ref_count);
        _ = queue.reclaim();
        try std.testing.expectEqual(@as(usize, 0), issuer.active());
        state.releasePrincipalNativeMemory(owner, fl);
    }
    // Retain failures cover before VMO/COW, target VMO, after VMO/COW.
    for (1..7) |nth| {
        const r = try mapped(state, fl, 5);
        const e = state.getVmaTable(owner).?.entryForVa(base).?;
        const cow = try state.createNativeCowTable(5, fl);
        try state.retainNativeCowTable(cow);
        e.cow_table = cow;
        state.refreshVmaReferences(e);
        const snapshot = e.*;
        var fault: RetainFailure = .{ .state = state, .nth = nth };
        if (split.prepare(&fault, owner, base + p, 3 * p, fl, issuer.interface(), &queue)) |value| {
            var draft = value;
            try std.testing.expect(nth > 5);
            draft.discard(&fault, fl, &queue);
        } else |err| {
            try std.testing.expectEqual(error.OutOfFreePages, err);
            try std.testing.expect(nth <= 5);
        }
        try std.testing.expectEqual(@as(usize, 1), state.getVmaTable(owner).?.active_count);
        try std.testing.expect(std.meta.eql(snapshot, e.*));
        try std.testing.expectEqual(@as(u32, 1), state.nativeVmoSlotConst(r).?.ref_count);
        try std.testing.expectEqual(@as(u32, 1), state.nativeCowTableSlotConst(cow).?.ref_count);
        _ = queue.reclaim();
        state.releasePrincipalNativeMemory(owner, fl);
    }
    // Both a failed ACK and a failpoint after complete preparation leave the
    // entire source visible. Returned metadata stays owned on issuer refusal.
    _ = try mapped(state, fl, 5);
    var draft = try split.prepare(state, owner, base + p, 3 * p, fl, issuer.interface(), &queue);
    var denied_ack: Ack = .{ .allow = false };
    try std.testing.expectError(error.InvalidState, draft.publish(state, fl, &denied_ack, Ack.run));
    draft.fail_before_publish = true;
    try std.testing.expectError(error.OutOfFreePages, draft.publish(state, fl, &denied_ack, Ack.run));
    try std.testing.expectEqual(@as(usize, 1), denied_ack.count);
    try std.testing.expectEqual(@as(usize, 1), state.getVmaTable(owner).?.active_count);
    draft.discard(state, fl, &queue);
    issuer.fail_return = true;
    try std.testing.expectEqual(@as(usize, 0), queue.reclaim());
    try std.testing.expect(issuer.active() != 0 and queue.head != null);
    issuer.fail_return = false;
    _ = queue.reclaim();
    try std.testing.expectEqual(@as(usize, 0), issuer.active());
    state.releasePrincipalNativeMemory(owner, fl);
    // Validation of a later incompatible fragment happens before metadata
    // acquisition; earlier eligible VMAs must not become a published prefix.
    _ = try mapped(state, fl, 9);
    try state.setVmaProtRange(owner, base + 3 * p, 3 * p, .{ .read = true, .pkey = 3 });
    const invalid_table = state.getVmaTable(owner).?;
    invalid_table.entryForVa(base + 6 * p).?.flags.shared = true;
    const acquisitions = issuer.calls;
    try std.testing.expectError(error.InvalidState, split.prepare(state, owner, base + p, 7 * p, fl, issuer.interface(), &queue));
    try std.testing.expectEqual(acquisitions, issuer.calls);
    for (0..9) |i| try std.testing.expect(!invalid_table.entryForVa(base + i * p).?.private_zero_base);
    state.releasePrincipalNativeMemory(owner, fl);

    // A real hole truncates the eligible prefix, rather than treating later
    // mappings as part of the same transaction.
    _ = try mapped(state, fl, 3);
    try state.munmapRangeWithFreeList(owner, base + p, p, fl);
    var prefix = try split.prepare(state, owner, base, 3 * p, fl, issuer.interface(), &queue);
    try std.testing.expectEqual(base + p, prefix.prefix_end);
    var prefix_ack: Ack = .{};
    try prefix.publish(state, fl, &prefix_ack, Ack.run);
    try std.testing.expect(state.getVmaTable(owner).?.entryForVa(base).?.private_zero_base);
    try std.testing.expect(state.getVmaTable(owner).?.entryForVa(base + p) == null);
    try std.testing.expect(!state.getVmaTable(owner).?.entryForVa(base + 2 * p).?.private_zero_base);
    prefix.discard(state, fl, &queue);
    _ = queue.reclaim();
    state.releasePrincipalNativeMemory(owner, fl);

    try allocationSweep(state, fl);
    std.debug.print("G2 prepared split: boundaries=5 cross-existing=3 metadata-OOM=3 retain-OOM=5 ACK/failpoint/metadata-return rollback passed\n", .{});
}
