const std = @import("std");
const vma = @import("vma.zig");
const types = @import("types.zig");
const vmo = @import("vmo.zig");

// Only storage leaves are substituted. The production call sites, COW offset
// calculation and dirty probe run unchanged, including in the before snapshot.
const Fixture = struct {
    const Self = @This();
    const Entries = struct {
        capacity: usize = 1,
        entry: types.VmaEntry = .{},
        pub fn get(e: *@This(), _: u32) ?*types.VmaEntry {
            return &e.entry;
        }
    };
    const Table = struct {
        entries: Entries = .{},
        pub fn entryForVa(t: *@This(), _: u64) ?*types.VmaEntry {
            return &t.entries.entry;
        }
    };
    table: Table = .{},
    slot: types.NativeVmoSlot = .{},
    dirty: ?u64 = null,
    base: ?u64 = 0x8000,
    detached_dirty: ?u64 = null,
    unique: bool = false,
    trace: [32]u8 = undefined,
    len: usize = 0,
    pub const dirtyCowMappingProt = vmo.dirtyCowMappingProt;
    pub const entryCowPageIndex = vmo.entryCowPageIndex;
    pub const entryDirtyPagePaddr = vmo.entryDirtyPagePaddr;
    pub const nativeVmoRefsEqual = vmo.nativeVmoRefsEqual;
    pub const copyPhysicalPage = vma.copyPhysicalPage;
    fn event(f: *Self, e: u8) void {
        f.trace[f.len] = e;
        f.len += 1;
    }
    pub fn isPageAligned(va: u64) bool {
        return va % 4096 == 0;
    }
    pub fn getVmaTable(f: *Self, _: types.PrincipalId) ?*Table {
        return &f.table;
    }
    pub fn vmaEntryForVaConst(f: *Self, _: types.PrincipalId, _: u64) ?*const types.VmaEntry {
        return &f.table.entries.entry;
    }
    pub fn nativeCowPagePaddr(f: *Self, _: types.NativeCowTableRef, page: u32) ?u64 {
        std.debug.assert(page == 3);
        f.event('C');
        return f.dirty;
    }
    pub fn nativeVmoSlotConst(f: *Self, _: types.NativeVmoRef) ?*const types.NativeVmoSlot {
        f.event('S');
        return &f.slot;
    }
    pub fn nativeVmoResolvedPagePaddrOrZero(f: *Self, _: types.NativeVmoRef, page: usize) ?u64 {
        std.debug.assert(page == 8);
        f.event('B');
        return f.base;
    }
    pub fn nativeVmoResolvedPagePaddr(f: *Self, ref: types.NativeVmoRef, page: usize) ?u64 {
        const pa = f.nativeVmoResolvedPagePaddrOrZero(ref, page) orelse return null;
        return if (pa == 0) null else pa;
    }
    pub fn pagerPageFailed(f: *Self, _: types.NativeVmoRef, _: u32) bool {
        f.event('F');
        return false;
    }
    pub fn nativeCowTableIsUnique(f: *Self, _: types.NativeCowTableRef) bool {
        f.event('U');
        return f.unique;
    }
    pub fn detachSharedEntryCowTable(f: *Self, _: *types.VmaEntry, _: *types.FreePageList) types.KernelError!void {
        f.event('D');
        f.dirty = f.detached_dirty;
    }
    pub fn installPrivateZeroPage(_: *Self, _: *types.VmaEntry, _: u64, _: u64, _: *types.FreePageList) types.KernelError!u64 {
        @panic("nonzero G1 trace must not enter zero installation");
    }
    pub fn resolvePrivateZeroFaultLocked(_: *Self, _: types.PrincipalId, _: u64, _: bool, _: bool, _: *types.FreePageList) types.KernelError!types.NativeVmaFaultMapping {
        @panic("nonzero G1 trace must not enter zero fault path");
    }
    // Unreached mutation/allocation leaves: a positive fixture must never
    // accidentally start changing ownership while testing rejection order.
    pub fn ensureEntryCowTable(_: *Self, _: *types.VmaEntry, _: *types.FreePageList) types.KernelError!void {
        return error.InvalidState;
    }
    pub fn setNativeCowPagePaddr(_: *Self, _: types.NativeCowTableRef, _: u32, _: u64, _: *types.FreePageList) types.KernelError!void {
        return error.InvalidState;
    }
    pub fn nativeVmoIsZeroOnDemand(_: *Self, _: types.NativeVmoRef) bool {
        return false;
    }
    pub fn allocPhysicalPage(_: *Self, _: *types.FreePageList) types.KernelError!struct { paddr: u64 } {
        return error.InvalidState;
    }

    fn init() Self {
        var f: Self = .{};
        f.table.entries.entry = .{
            .active = true,
            .start_va = 0x100000,
            .size_bytes = 3 * 4096,
            .prot = .{ .read = true, .write = true },
            .flags = .{ .private = true },
            .vmo = .{ .index = 0, .generation = 1 },
            .vmo_offset = 7 * 4096,
            .cow_table = .{ .index = 0, .generation = 1 },
            .cow_page_offset = 2,
        };
        f.slot.kind = .pager;
        f.slot.page_count = 9;
        f.slot.pager_port = .{ .index = 0, .generation = 1 };
        return f;
    }
    fn check(f: *Self, label: []const u8, expected: []const u8) !void {
        std.debug.print("G1 trace {s}: {s}\n", .{ label, f.trace[0..f.len] });
        try std.testing.expectEqualStrings(expected, f.trace[0..f.len]);
    }
};

pub fn run() !void {
    const owner: types.PrincipalId = @enumFromInt(1);
    const va = 0x101000;
    for ([_]bool{ false, true }) |attached| {
        var f = Fixture.init();
        f.slot.kind = .page_view;
        f.slot.page_view_sparse = true;
        if (!attached) f.slot.pager_port = .{};
        f.base = null;
        const fault = vma.pendingPagerFaultPage(&f, owner, va, false, false);
        try std.testing.expectEqual(attached, fault != null);
        if (fault) |page| try std.testing.expectEqual(@as(u32, 8), page.index);
    }
    // R1: full table x dirty x predicate matrix, plus a valid pending pager
    // case. No table means no COW storage lookup even if dirty is configured.
    for ([_]bool{ false, true }) |table| {
        for ([_]bool{ false, true }) |hit| {
            for (0..4) |gate| {
                var f = Fixture.init();
                if (!table) f.table.entries.entry.cow_table = .{};
                f.dirty = if (hit) 0x9000 else null;
                switch (gate) {
                    0 => f.slot.kind = .anonymous,
                    1 => f.slot.pager_port = .{},
                    2 => f.slot.page_count = 8,
                    else => f.base = null,
                }
                const result = vma.pendingPagerFaultPage(&f, owner, va, false, false);
                try std.testing.expectEqual(gate == 3 and !(table and hit), result != null);
                const expected = if (table and hit) "C" else if (gate == 3) (if (table) "CSBF" else "SBF") else (if (table) "CS" else "S");
                var label: [80]u8 = undefined;
                try f.check(try std.fmt.bufPrint(&label, "R1 table={} hit={} gate={}", .{ table, hit, gate }), expected);
            }
        }
    }
    // R2: stale offset is rejected before *any* backing result is observed.
    // Exercise resident/hole/unavailable and preserve owned-winner precedence.
    for ([_]?u64{ 0x8000, 0, null }) |base| {
        for ([_]bool{ false, true }) |commit| {
            var f = Fixture.init();
            f.base = base;
            const e = &f.table.entries.entry;
            const plan: types.NativeVmaFaultPlan = .{ .kind = .allocate_copy, .fault_page_va = va, .vmo = e.vmo, .cow_table = e.cow_table, .vmo_page_index = 7, .source_paddr = 0x8000 };
            var free: types.FreePageList = .{};
            if (commit) try std.testing.expect(vma.commitNativeVmaCowMapping(&f, owner, plan, 0xa000, &free) == null) else try std.testing.expect(!vma.nativeVmaCowPlanSourceIsCurrent(&f, owner, plan));
            try f.check(if (commit) "R2 stale commit" else "R2 stale source", "C");
        }
    }
    for ([_]bool{ false, true }) |commit| {
        var f = Fixture.init();
        f.dirty = 0x9000;
        f.unique = true;
        const e = &f.table.entries.entry;
        const plan: types.NativeVmaFaultPlan = .{ .kind = .allocate_copy, .fault_page_va = va, .vmo = e.vmo, .cow_table = e.cow_table, .vmo_page_index = 7, .source_paddr = 0x8000 };
        var free: types.FreePageList = .{};
        if (commit) {
            const mapping = vma.commitNativeVmaCowMapping(&f, owner, plan, 0xa000, &free) orelse return error.TestUnexpectedResult;
            try std.testing.expectEqual(@as(u64, 0x9000), mapping.paddr);
        } else try std.testing.expect(!vma.nativeVmaCowPlanSourceIsCurrent(&f, owner, plan));
        try f.check(if (commit) "R2 owned commit" else "R2 owned source", if (commit) "CU" else "C");
    }
    // Valid index controls prove the delayed backing step is reached exactly
    // once, rather than making every rejection pass by suppressing all reads.
    for ([_]bool{ false, true }) |commit| {
        var f = Fixture.init();
        const e = &f.table.entries.entry;
        const plan: types.NativeVmaFaultPlan = .{ .kind = .allocate_copy, .fault_page_va = va, .vmo = e.vmo, .cow_table = e.cow_table, .vmo_page_index = 8, .source_paddr = 0x7000 };
        var free: types.FreePageList = .{};
        if (commit) try std.testing.expect(vma.commitNativeVmaCowMapping(&f, owner, plan, 0xa000, &free) == null) else try std.testing.expect(!vma.nativeVmaCowPlanSourceIsCurrent(&f, owner, plan));
        try f.check(if (commit) "R2 valid commit" else "R2 valid source", "CB");
    }
    // R3: defensive detach miss must remain owned-only, as must a hit.
    for ([_]?u64{ null, 0xb000 }) |after| {
        var f = Fixture.init();
        f.dirty = 0x9000;
        f.detached_dirty = after;
        var free: types.FreePageList = .{};
        const result = vma.ensureNativeVmaCowMappingLockedSlow(&f, owner, va, true, false, &free);
        try std.testing.expectEqual(after != null, result != null);
        if (result) |mapping| try std.testing.expectEqual(after.?, mapping.paddr);
        try f.check(if (after == null) "R3 detach miss" else "R3 detach hit", "CUDC");
    }
}
