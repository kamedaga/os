//! Read-only process mapping totals. K pins capability/VMA object identities;
//! the target A transaction pins page tables and interval indexes. No pointers
//! or physical addresses cross the native inspection boundary.
const kernel = @import("../kernel.zig");
const vm = @import("user_vm.zig");
const Space = @import("address_space.zig").UserAddressSpace;

pub const Usage = struct { virtual_bytes: u64 = 0, resident_ram_bytes: u64 = 0, resident_device_bytes: u64 = 0 };
const Span = struct { start: u64, end: u64 };
const Union = struct {
    end: u64 = 0,
    bytes: u64 = 0,
    fn add(self: *Union, span: Span) void {
        const start = @max(self.end, span.start);
        if (span.end > start) self.bytes +|= span.end - start;
        self.end = @max(self.end, span.end);
    }
};

fn rawDeviceAfter(state: anytype, principal: kernel.PrincipalId, cursor: u64) ?Span {
    var best: ?Span = null;
    for (0..state.fd_objects.capacity) |i| {
        const object = state.fd_objects.get(@intCast(i)) orelse continue;
        if (object.kind != .mmio_region) continue;
        const region = object.payload.mmio_region;
        if (region.owner_principal_raw != @intFromEnum(principal) or region.user_va == 0 or region.size == 0) continue;
        const span = Span{ .start = region.user_va, .end = region.user_va +| region.size };
        if (span.end <= cursor) continue;
        if (best == null or span.start < best.?.start) best = span;
    }
    return best;
}

pub fn snapshot(state: anytype, principal: kernel.PrincipalId) ?Usage {
    if (!vm.lockVmTransaction(principal)) return null;
    defer vm.unlockVmTransaction(principal);
    const space = vm.getUserSpace(principal) orelse return null;
    const table = state.getVmaTableConst(principal) orelse return null;
    // Both streams are individually ordered and may overlap each other.
    // A reservation backs native eager mappings, while VMAs cover lazy ones;
    // adding their sizes independently would double-count ordinary mmap RAM.
    var reserved = space.reservation_index.first;
    var vma = table.address_index.first;
    var ranges: Union = .{};
    var raw_virtual = rawDeviceAfter(state, principal, 0);
    while (reserved != null or vma != null or raw_virtual != null) {
        if (raw_virtual != null and (reserved == null or raw_virtual.?.start <= reserved.?.base_va) and
            (vma == null or raw_virtual.?.start <= vma.?.start_va)) {
            const span = raw_virtual.?;
            ranges.add(span);
            raw_virtual = rawDeviceAfter(state, principal, ranges.end);
            continue;
        }
        if (reserved != null and (vma == null or reserved.?.base_va <= vma.?.start_va)) {
            const entry = reserved.?;
            ranges.add(.{ .start = entry.base_va, .end = entry.base_va +| (entry.page_count *| 4096) });
            reserved = @constCast(&space.reservation_index).successor(entry);
        } else {
            const entry = vma.?;
            ranges.add(.{ .start = entry.start_va, .end = entry.endVa() });
            vma = @constCast(&table.address_index).successor(entry);
        }
    }
    const total_pages = vm.presentUserPageCount(space) orelse return null;
    var result: Usage = .{ .virtual_bytes = ranges.bytes, .resident_ram_bytes = total_pages *| 4096 };
    // Device VMAs and eager raw MMIO mappings are a second union. Count only
    // their present leaves, once, and subtract them from RAM residency.
    vma = table.address_index.first;
    var raw = rawDeviceAfter(state, principal, 0);
    var end: u64 = 0;
    while (vma != null or raw != null) {
        while (vma) |entry| {
            if (entry.device_backing) break;
            vma = @constCast(&table.address_index).successor(entry);
        }
        if (vma == null and raw == null) break;
        var span: Span = undefined;
        if (raw != null and (vma == null or raw.?.start <= vma.?.start_va)) {
            span = raw.?;
            raw = rawDeviceAfter(state, principal, @max(end, span.end));
        } else {
            const entry = vma.?;
            span = .{ .start = entry.start_va, .end = entry.endVa() };
            vma = @constCast(&table.address_index).successor(entry);
        }
        if (span.end > @max(end, span.start)) {
            const pages = vm.presentUserPagesInRange(space, @max(end, span.start), span.end) orelse return null;
            result.resident_device_bytes +|= pages *| 4096;
        }
        end = @max(end, span.end);
    }
    if (result.resident_device_bytes > result.resident_ram_bytes) return null;
    result.resident_ram_bytes -= result.resident_device_bytes;
    return result;
}

test "mapping totals union overlapping native reservations and lazy VMAs" {
    const std = @import("std");
    var total: Union = .{};
    for ([_]Span{ .{ .start=0x1000,.end=0x5000 }, .{ .start=0x2000,.end=0x3000 }, .{ .start=0x4000,.end=0x8000 }, .{ .start=0x9000,.end=0xa000 } }) |span| total.add(span);
    try std.testing.expectEqual(@as(u64, 0x8000), total.bytes);
}
