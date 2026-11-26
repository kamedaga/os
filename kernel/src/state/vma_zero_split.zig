//! G2-only host entry to the production VMA publication primitives. No syscall
//! imports this module. K -> A -> V exclusion spans prepare through publish;
//! the host caller supplies the synchronous PTE withdrawal/ACK boundary.
const std = @import("std");
const builtin = @import("builtin");
const types = @import("types.zig");
const vma = @import("vma.zig");
const retire = @import("../memory/discard_pages.zig");
const storage = @import("../memory/owned_storage.zig");
const vm = @import("../memory/user_vm.zig");
const diagnostics = @import("../sync/lock_diagnostics.zig");

const Fragment = struct { index: usize = 0, entry: types.VmaEntry = .{}, retained: bool = false };
const Record = struct {
    next: ?*Record = null,
    batch: *retire.Batch,
    original_index: usize,
    original: types.VmaEntry,
    fragments: [3]Fragment = .{ .{}, .{}, .{} },
    count: usize = 0,
};
const record_offset = std.mem.alignForward(usize, @sizeOf(retire.Batch), @alignOf(Record));
comptime { std.debug.assert(record_offset + @sizeOf(Record) <= 4096); }
fn noData(_: *anyopaque, _: u64) bool { @panic("split metadata cannot own data pages"); }

pub const Plan = struct {
    owner: types.PrincipalId,
    hold: diagnostics.Hold = .{},
    start: u64,
    prefix_end: u64,
    head: ?*Record = null,
    tail: ?*Record = null,
    active: bool = true,
    published: bool = false,
    // This is an internal defensive failpoint, after all drafts are prepared
    // but before invalidation/publication. It must not expose a prefix.
    fail_before_publish: bool = false,

    pub fn discard(plan: *Plan, self: anytype, fl: *types.FreePageList, queue: *retire.Queue) void {
        var cursor = plan.head;
        while (cursor) |record| {
            const next = record.next;
            for (record.fragments[0..record.count]) |*fragment| {
                if (!fragment.retained) continue;
                if (!fragment.entry.cow_table.isNull()) self.releaseNativeCowTable(fragment.entry.cow_table, fl);
                self.releaseNativeVmoWithFreeList(fragment.entry.vmo, fl);
                fragment.retained = false;
            }
            // Records share their batch's mapped extent. Queueing owned=0
            // preserves metadata ownership if its issuer rejects the return.
            queue.push(record.batch) catch unreachable;
            cursor = next;
        }
        plan.head = null;
        plan.tail = null;
        plan.active = false;
    }

    /// All fallible reservations and retains have completed. The callback
    /// returns only after old PTE aliases are absent and shootdown ACKs arrived.
    /// Callback failure leaves content/metadata unchanged (PTEs may be absent).
    pub fn publish(plan: *Plan, self: anytype, fl: *types.FreePageList, context: anytype, comptime invalidate: anytype) types.KernelError!void {
        plan.hold.assertCurrent();
        if (comptime builtin.is_test) if (vm.test_require_fault_exclusion) vm.assertSharedVmHeld();
        if (!plan.active or plan.published or plan.prefix_end <= plan.start) return error.InvalidState;
        if (plan.fail_before_publish) return error.OutOfFreePages;
        if (!invalidate(context, plan.start, plan.prefix_end - plan.start)) return error.InvalidState;
        // A callback cannot hand a prepared plan across a new acquisition.
        plan.hold.assertCurrent();
        if (comptime builtin.is_test) if (vm.test_require_fault_exclusion) vm.assertSharedVmHeld();
        const table = self.getVmaTable(plan.owner) orelse unreachable;
        var cursor = plan.head;
        while (cursor) |record| : (cursor = record.next) {
            // The enclosing A/V interval forbids mutation since prepare. There
            // is no fallible preparation after this first visible cut. Final
            // release may reject a PMM return, but keeps its existing owner.
            const live = table.entries.get(@intCast(record.original_index)).?;
            std.debug.assert(live.start_va == record.original.start_va and live.size_bytes == record.original.size_bytes);
            vma.clearVmaEntry(table, record.original_index);
            for (record.fragments[0..record.count]) |*fragment| {
                self.installVmaEntry(table, fragment.index, fragment.entry);
                fragment.retained = false;
            }
            // No candidate/collector is introduced here. Existing final-drop
            // handling retains any rejected page return; shared old slices
            // intentionally remain for G3's separate coverage work.
            if (!record.original.cow_table.isNull()) self.releaseNativeCowTable(record.original.cow_table, fl);
            self.releaseNativeVmoWithFreeList(record.original.vmo, fl);
        }
        plan.published = true;
    }
};

fn slice(original: types.VmaEntry, start: u64, end: u64, zero: bool) types.KernelError!types.VmaEntry {
    var entry = original;
    const delta = start - original.start_va;
    entry.start_va = start;
    entry.size_bytes = end - start;
    entry.vmo_offset = std.math.add(u64, original.vmo_offset, delta) catch return error.InvalidState;
    const cow_delta = std.math.cast(u32, delta / 4096) orelse return error.InvalidState;
    entry.cow_page_offset = std.math.add(u32, original.cow_page_offset, cow_delta) catch return error.InvalidState;
    if (zero) {
        entry.private_zero_base = true;
        entry.cow_table = .{};
        entry.cow_page_offset = 0;
    }
    return entry;
}
fn retain(self: anytype, fragment: *Fragment) types.KernelError!void {
    try self.retainNativeVmo(fragment.entry.vmo);
    if (!fragment.entry.cow_table.isNull()) self.retainNativeCowTable(fragment.entry.cow_table) catch |err| {
        self.releaseNativeVmo(fragment.entry.vmo);
        return err;
    };
    fragment.retained = true;
}

/// The only baseline-producing entrance is a host fixture. Real advice keeps
/// the existing eligibility/EINVAL behavior. This helper shares actual slot,
/// index, reference and publication code with mprotect/MAP_FIXED/mremap.
pub fn prepare(self: anytype, owner: types.PrincipalId, start: u64, size: u64, fl: *types.FreePageList, allocator: storage.Allocator, queue: *retire.Queue) types.KernelError!Plan {
    if (!builtin.is_test) @compileError("G2 zero split is a host-only internal entry");
    if (size == 0 or start % 4096 != 0 or size % 4096 != 0) return error.InvalidState;
    const end = std.math.add(u64, start, size) catch return error.InvalidState;
    const hold = vm.captureFaultAddressSpaceHold(owner);
    if (vm.test_require_fault_exclusion) vm.assertSharedVmHeld();
    const table = self.getVmaTable(owner) orelse return error.InvalidState;
    var plan: Plan = .{ .owner = owner, .hold = hold, .start = start, .prefix_end = start };
    errdefer plan.discard(self, fl, queue);
    // Validate the complete contiguous prefix before reserving even metadata.
    var cursor = start;
    while (cursor < end) {
        const entry = table.entryForVa(cursor) orelse break;
        if (!entry.active or !entry.flags.private or entry.flags.shared or !entry.flags.anonymous or entry.device_backing) return error.InvalidState;
        const slot = self.nativeVmoSlotConst(entry.vmo) orelse return error.InvalidState;
        if (slot.kind != .anonymous or !slot.backing.parent.ref.isNull() or slot.ram_cache_state != .wb) return error.InvalidState;
        if (entry.start_va % 4096 != 0 or entry.size_bytes % 4096 != 0 or entry.vmo_offset % 4096 != 0 or entry.endVa() <= cursor) return error.InvalidState;
        if (entry.vmo_offset > slot.size_bytes or entry.size_bytes > slot.size_bytes - entry.vmo_offset) return error.InvalidState;
        if (!entry.cow_table.isNull()) {
            const cow = self.nativeCowTableSlotConst(entry.cow_table) orelse return error.InvalidState;
            if (entry.cow_page_offset > cow.page_count or entry.size_bytes / 4096 > cow.page_count - entry.cow_page_offset) return error.InvalidState;
        }
        cursor = @min(end, entry.endVa());
    }
    plan.prefix_end = cursor;
    if (cursor == start) return error.InvalidState;
    var reserved: [2]usize = undefined;
    var reserved_count: usize = 0;
    cursor = start;
    while (cursor < plan.prefix_end) {
        const original = table.entryForVa(cursor).?.*;
        const cut_end = @min(plan.prefix_end, original.endVa());
        const original_index: usize = original.references.?.address_node.key.slot;
        const batch = retire.prepare(allocator, fl, noData, .{}, 1, &.{.{ .index = 0, .paddr = 0 }}) catch return error.OutOfFreePages;
        const raw: [*]u8 = batch.metadata.bytes.ptr;
        const record: *Record = @ptrCast(@alignCast(raw + record_offset));
        record.* = .{ .batch = batch, .original_index = original_index, .original = original };
        if (plan.tail) |tail| tail.next = record else plan.head = record;
        plan.tail = record;
        // The range can have only two outer partial boundaries. Every target
        // reuses its source slot, so this fixed array is a proven bound rather
        // than an arbitrary limit on the number of affected VMAs.
        if (cursor > original.start_va) {
            const index = vma.selectPreparedVmaIndexForTest(table, 0, 0, false, reserved[0..reserved_count]) orelse return error.OutOfFreePages;
            reserved[reserved_count] = index;
            reserved_count += 1;
            record.fragments[record.count] = .{ .index = index, .entry = try slice(original, original.start_va, cursor, false) };
            try retain(self, &record.fragments[record.count]);
            record.count += 1;
        }
        record.fragments[record.count] = .{ .index = original_index, .entry = try slice(original, cursor, cut_end, true) };
        try retain(self, &record.fragments[record.count]);
        record.count += 1;
        if (cut_end < original.endVa()) {
            const index = vma.selectPreparedVmaIndexForTest(table, 0, 0, false, reserved[0..reserved_count]) orelse return error.OutOfFreePages;
            reserved[reserved_count] = index;
            reserved_count += 1;
            record.fragments[record.count] = .{ .index = index, .entry = try slice(original, cut_end, original.endVa(), false) };
            try retain(self, &record.fragments[record.count]);
            record.count += 1;
        }
        cursor = cut_end;
    }
    return plan;
}
