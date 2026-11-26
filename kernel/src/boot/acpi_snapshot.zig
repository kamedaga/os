//! Bootstrap copy for a userland ACPI interpreter. The VMO is a stream of
//! self-sized SDTs. Embedded firmware addresses are descriptive, never grants.
const std = @import("std");
const tables = @import("../acpi_tables.zig");
const kernel = @import("../kernel.zig");
const copy = @import("../user_copy.zig");

pub const Snapshot = struct { fd: u64 = 0, size: u64 = 0 };

const TableStream = struct {
    prefix: [4]?tables.Table,
    index: usize = 0,
    root: tables.RootEntries,

    fn init(rsdp: u64) ?TableStream {
        const root = tables.rootEntries(rsdp) orelse return null;
        var search = root;
        const fadt = search.nextMatching("FACP", 116) orelse return null;
        search = root;
        const ecdt = search.nextMatching("ECDT", 66);
        search = root;
        return .{
            .prefix = .{ fadt, tables.dsdtFromFadt(fadt.bytes) orelse return null, ecdt, search.nextMatching("MCFG", 44) },
            .root = root,
        };
    }

    fn next(self: *TableStream) !?tables.Table {
        while (self.index < self.prefix.len) {
            const table = self.prefix[self.index];
            self.index += 1;
            if (table != null) return table;
        }
        return self.root.nextSsdt();
    }
};

/// Firmware mappings stay owned by the boot window. Prime the complete stream
/// before AP startup: after sealing, a mapped header alone cannot satisfy a
/// multi-page SSDT read. The VMO copy still validates the firmware again.
pub fn prepare(rsdp: u64) void {
    const log = @import("../kernel_log.zig");
    var reader = TableStream.init(rsdp) orelse {
        log.write("boot: ACPI snapshot preparation missing root, FADT or DSDT\n");
        return;
    };
    var count: usize = 0;
    var size: usize = 0;
    while (reader.next() catch |err| {
        log.writeFmt("boot: ACPI snapshot preparation failed after {} tables: {s}\n", .{ count, @errorName(err) });
        return;
    }) |table| {
        count += 1;
        size = std.math.add(usize, size, table.bytes.len) catch {
            log.write("boot: ACPI snapshot size overflow\n");
            return;
        };
    }
    log.writeFmt("boot: ACPI snapshot prepared tables={} bytes={}\n", .{ count, size });
}

pub fn create(state: *kernel.KernelState, principal: kernel.PrincipalId, rsdp: u64, fl: *kernel.FreePageList) !Snapshot {
    const stream = TableStream.init(rsdp) orelse return .{};
    var size: usize = 0;
    var reader = stream;
    while (try reader.next()) |t| size = try std.math.add(usize, size, t.bytes.len);
    // Firmware may occupy sub-page extents. Copy only verified table bytes;
    // mapping firmware pages would also expose adjacent unrelated objects.
    const fd = try state.createAnonymousVmoFd(principal, size, .{
        .inspect = true, .read = true, .map_read = true, .transfer = true, .close = true,
    }, .{ .private = true }, 16);
    errdefer _ = state.closeFdWithFreeList(principal, fd, fl) catch @panic("ACPI snapshot fd rollback");
    const ref = state.nativeVmoRefForFd(principal, fd) orelse return error.InvalidState;
    reader = stream;
    var offset: usize = 0;
    var page: u64 = 0;
    while (try reader.next()) |table| {
        var bytes = table.bytes;
        if (bytes.len > size - offset) return error.InvalidTable;
        while (bytes.len != 0) {
            const within = offset % 4096;
            if (within == 0) {
                page = (try state.allocPhysicalPage(fl)).paddr;
                state.installNativeVmoPages(ref, offset / 4096, &.{page}, fl) catch |err| {
                    fl.appendPage(page) catch @panic("ACPI snapshot page rollback");
                    return err;
                };
            }
            const length = @min(bytes.len, 4096 - within);
            if (!copy.writePhysicalBytes(page + within, bytes[0..length])) return error.InvalidState;
            offset += length;
            bytes = bytes[length..];
        }
    }
    if (offset != size) return error.InvalidTable;
    return .{ .fd = fd, .size = size };
}
