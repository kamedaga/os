const mmio = @import("memory/mmio.zig");
const builtin = @import("builtin");
const lock_diagnostics = @import("sync/lock_diagnostics.zig");
const std = @import("std");
const acpi_tables = @import("acpi_tables.zig");
const user_copy = @import("user_copy.zig");
const boot_scratch = @import("boot/boot_scratch.zig");

pub const Location = struct {
    bus: u8,
    device: u8,
    function: u8,
};

pub const pci_resource_id_prefix: u64 = 0x50434900_00000000;
pub const pci_resource_id_mask: u64 = 0xffffffff_00000000;

pub const interrupt_vector_base: u8 = 0x50;
pub const interrupt_vectors_per_device: u8 = 16;
// 0xf0..0xff stays outside device routing; each routed device needs a
// contiguous MSI block. This finite APIC budget is independent of PCI count.
pub const interrupt_vector_end_exclusive: u8 = 0xf0;
pub const interrupt_device_count: usize =
    (interrupt_vector_end_exclusive - interrupt_vector_base) / interrupt_vectors_per_device;
pub const interrupt_vector_count: u8 =
    @intCast(interrupt_device_count * @as(usize, interrupt_vectors_per_device));

pub const InterruptRoute = struct {
    device: u64,
    entry: u8,
};

var interrupt_route_devices: [interrupt_device_count]u64 =
    [_]u64{0} ** interrupt_device_count;
var interrupt_route_leases: [interrupt_device_count]u16 =
    [_]u16{0} ** interrupt_device_count;
var interrupt_route_retired: [interrupt_device_count][4]u16 =
    [_][4]u16{.{ 0, 0, 0, 0 }} ** interrupt_device_count;
// A single-message MSI without per-vector pending bits can be stopped, but
// cannot prove that the device has no latent source after its owner retires.
// Keep its vector unavailable until a reset-aware handoff exists.
var interrupt_route_no_pending_reuse: [interrupt_device_count]u16 =
    [_]u16{0} ** interrupt_device_count;

pub fn kernelStaticStorageEndAddr() usize {
    var end = @intFromPtr(&interrupt_route_devices) + @sizeOf(@TypeOf(interrupt_route_devices));
    end = @max(end, @intFromPtr(&interrupt_route_leases) + @sizeOf(@TypeOf(interrupt_route_leases)));
    end = @max(end, @intFromPtr(&interrupt_route_retired) + @sizeOf(@TypeOf(interrupt_route_retired)));
    end = @max(end, @intFromPtr(&interrupt_route_no_pending_reuse) + @sizeOf(@TypeOf(interrupt_route_no_pending_reuse)));
    end = @max(end, @intFromPtr(&device_apertures) + @sizeOf(@TypeOf(device_apertures)));
    end = @max(end, @intFromPtr(&ecam_windows) + @sizeOf(@TypeOf(ecam_windows)));
    if (comptime lock_diagnostics.enabled) end = @max(end, @intFromPtr(&config_record) + @sizeOf(@TypeOf(config_record)));
    return @max(end, @intFromPtr(&config_lock) + @sizeOf(@TypeOf(config_lock)));
}

pub const bar_flag_io: u64 = 1 << 0;
pub const bar_flag_mem: u64 = 1 << 1;
pub const bar_flag_prefetchable: u64 = 1 << 2;
pub const bar_flag_64bit: u64 = 1 << 3;

pub const BarInfo = struct {
    start: u64,
    size: u64,
    flags: u64,

    pub fn end(self: BarInfo) ?u64 {
        if (self.size == 0) return null;
        const value, const overflow = @addWithOverflow(self.start, self.size - 1);
        if (overflow != 0) return null;
        return value;
    }
};

/// A BAR capability includes its containing pages. Subpage BAR users must
/// retain the original in-page register offset; no neighboring page is granted.
pub fn barMappingPaddr(info: BarInfo, page_offset: u64, map_size: u64) ?u64 {
    if ((info.flags & bar_flag_mem) == 0 or info.size == 0 or map_size == 0 or
        ((page_offset | map_size) & 4095) != 0) return null;
    _ = info.end() orelse return null;
    const first_page = info.start & ~@as(u64, 4095);
    if (first_page == 0) return null;
    const span = std.math.add(u64, info.start - first_page, info.size) catch return null;
    const rounded = std.math.add(u64, span, 4095) catch return null;
    const aperture = rounded & ~@as(u64, 4095);
    if (page_offset >= aperture or map_size > aperture - page_offset) return null;
    const paddr = std.math.add(u64, first_page, page_offset) catch return null;
    _ = std.math.add(u64, paddr, map_size - 1) catch return null;
    return paddr;
}

const BarAperture = struct {
    info: BarInfo,
    low: u32,
    high: u32,
};
const DeviceApertures = struct {
    resource_id: u64 = 0,
    vendor_device: u32 = 0,
    subsystem_id: u16 = 0,
    class_code: u32 = 0,
    claimed: bool = false,
    bar_assignment_failed: bool = false,
    sizing_slots: u8 = 0,
    intel_asls: ?u32 = null,
    bars: [6]?BarAperture = [_]?BarAperture{null} ** 6,
};
var device_apertures: []DeviceApertures = &.{};
pub const PlatformWindow = @import("kernel_abi_root").fd_abi.PlatformWindow;
const max_gpio_windows = 5;
var gpio_windows: [max_gpio_windows]PlatformWindow = undefined;
var gpio_window_count: usize = 0;

// The boot owner declares fixed platform decoding before distributing device
// capabilities. Keep the reservation across individual driver lifetimes:
// closing a mapping does not disable the chipset's physical decoder.
pub fn reserveGpioWindows(windows: []const PlatformWindow) bool {
    if (windows.len == 0 or windows.len > max_gpio_windows) return false;
    const flags = lockConfig();
    defer unlockConfig(flags);
    if (gpio_window_count != 0) return false;
    for (windows, 0..) |w, i| {
        if (w.bytes == 0 or w.bytes > 65536 or (w.start | w.bytes) % 4096 != 0) return false;
        const end = std.math.add(u64, w.start, w.bytes) catch return false;
        for (windows[0..i]) |previous| {
            if (previous.start < end and w.start < previous.start + previous.bytes) return false;
        }
        if (!pciDecodeRangeFreeLocked(w.start, end)) return false;
        var page = w.start;
        while (page < end) : (page += 4096) {
            if (!@import("user_copy.zig").firmwareRegisterPageAllowed(page)) return false;
        }
    }
    @memcpy(gpio_windows[0..windows.len], windows);
    gpio_window_count = windows.len;
    return true;
}

pub fn gpioWindow(index: usize) ?PlatformWindow {
    const flags = lockConfig();
    defer unlockConfig(flags);
    return if (index < gpio_window_count) gpio_windows[index] else null;
}

var root_bar_assigned = false;

pub const BootFunction = struct {
    resource_id: u64,
    vendor_id: u16,
    device_id: u16,
    subsystem_id: u16,
    class_code: u32,
    bus: u8,
    device: u8,
    function: u8,
};

pub fn bootFunctionCount() usize {
    return device_apertures.len;
}

// Legacy VGA ports are global aliases, not an endpoint BAR. The initial
// contract admits only a single root-bus VGA with no bridge forwarding or
// competing I/O aperture. K pins ownership and config_lock pins the decode
// evidence through the byte operation; no routing/configuration is changed.
fn legacyVgaIoTransaction(entries: []const DeviceApertures, resource: u64,
    port: u64, width: u64, writing: bool, value: u64, io: anytype) ?u8
{
    if (width != 1 or (writing and value > 255)) return null;
    if (writing) {
        if (port != 0x3c2 and port != 0x3c4 and port != 0x3c5) return null;
    } else if (port != 0x3c5 and port != 0x3cc) return null;
    var target: ?DeviceApertures = null;
    var vga_count: usize = 0;
    for (entries) |entry| {
        const loc = locationFromResourceId(entry.resource_id) orelse return null;
        if (io.readConfig(loc, 0, 4) != entry.vendor_device or
            io.readConfig(loc, 8, 4) >> 8 != entry.class_code) return null;
        const kind = entry.class_code >> 8;
        if (kind == 0x0300 or kind == 0x0001) vga_count += 1;
        if (entry.resource_id == resource) target = entry;
        if (kind == 0x0604 and io.readConfig(loc, 0x3e, 2) & 8 != 0) return null;
        // Bridge capture deliberately performs no BAR sizing writes. Read
        // actual BAR encodings too: an unrecorded I/O aperture has no proven
        // extent, so it cannot be assumed disjoint from these global ports.
        const header = io.readConfig(loc, 0x0e, 1) & 0x7f;
        const bar_count: usize = switch (header) { 0 => 6, 1 => 2, else => return null };
        var index: usize = 0;
        while (index < bar_count) : (index += 1) {
            const raw = io.readConfig(loc, @as(u32, @intCast(0x10 + index * 4)), 4);
            if (raw & 1 == 0) {
                if (entry.bars[index]) |bar| if (bar.info.flags & bar_flag_io != 0) return null;
                if (raw & 6 == 4) {
                    // The upper address DWORD may have bit zero set; it is
                    // not an independent I/O BAR or an authority to ports.
                    if (index + 1 >= bar_count) return null;
                    index += 1;
                } else if (raw & 6 == 6) return null;
                continue;
            }
            const aperture = entry.bars[index] orelse return null;
            if (aperture.info.flags & bar_flag_io == 0) return null;
            // A reassigned I/O BAR invalidates the boot-time conflict proof.
            if (raw != aperture.low) return null;
            const end = aperture.info.end() orelse return null;
            if (aperture.info.start <= port and port <= end) return null;
        }
    }
    const owner = target orelse return null;
    const loc = locationFromResourceId(owner.resource_id) orelse return null;
    if (vga_count != 1 or !owner.claimed or owner.class_code != 0x030000 or loc.bus != 0 or
        io.readConfig(loc, 0x0e, 1) & 0x7f != 0 or io.readConfig(loc, 4, 2) & 1 == 0) return null;
    if (writing) {
        io.writeByte(@intCast(port), @intCast(value));
        return 0;
    }
    return io.readByte(@intCast(port));
}

const NativeLegacyVgaIo = struct {
    fn readConfig(_: @This(), loc: Location, offset: u32, width: u32) u32 {
        return readLegacyConfig(NativeConfigIo{}, loc, @intCast(offset), width);
    }
    fn readByte(_: @This(), port: u16) u8 { return inb(port); }
    fn writeByte(_: @This(), port: u16, value: u8) void { outb(port, value); }
};

pub fn legacyVgaIo(resource: u64, port: u64, width: u64, writing: bool, value: u64) ?u8 {
    // The syscall holds K first, matching the existing K -> config lock order.
    const flags = lockConfig();
    defer unlockConfig(flags);
    return legacyVgaIoTransaction(device_apertures, resource, port, width, writing, value, NativeLegacyVgaIo{});
}

test "PCI legacy VGA byte IO proves ownership identity decode and global conflicts before access" {
    const Mock = struct {
        entries: []const DeviceApertures,
        command: u32 = 1,
        header: u32 = 0,
        forwarding: u32 = 0,
        identity_bad: bool = false,
        class_bad: bool = false,
        bar_bad: bool = false,
        unrecorded_bridge_io: bool = false,
        accesses: usize = 0,
        fn readConfig(self: *@This(), loc: Location, offset: u32, _: u32) u32 {
            for (self.entries) |entry| {
                if (entry.resource_id != resourceIdFromLocation(loc)) continue;
                return switch (offset) {
                    0 => entry.vendor_device ^ @as(u32, @intFromBool(self.identity_bad)),
                    8 => (entry.class_code ^ @as(u32, @intFromBool(self.class_bad))) << 8,
                    4 => self.command,
                    0x0e => if (entry.class_code >> 8 == 0x0604) 1 else self.header,
                    0x3e => self.forwarding,
                    else => blk: {
                        if (offset < 0x10 or offset >= 0x28) break :blk 0;
                        if (offset == 0x10 and entry.class_code >> 8 == 0x0604 and self.unrecorded_bridge_io)
                            break :blk 0x3c1;
                        const index = (offset - 0x10) / 4;
                        if (entry.bars[index]) |bar| break :blk bar.low ^ @as(u32, @intFromBool(self.bar_bad));
                        if (index > 0) if (entry.bars[index - 1]) |bar|
                            if (bar.low & 7 == 4) break :blk bar.high;
                        break :blk 0;
                    },
                };
            }
            return 0xffffffff;
        }
        fn readByte(self: *@This(), _: u16) u8 { self.accesses += 1; return 0xa5; }
        fn writeByte(self: *@This(), _: u16, _: u8) void { self.accesses += 1; }
    };
    const resource = resourceIdFromLocation(.{ .bus = 0, .device = 2, .function = 0 });
    const base = DeviceApertures{ .resource_id = resource, .vendor_device = 0x9a498086,
        .class_code = 0x030000, .claimed = true };
    var entries = [_]DeviceApertures{base};
    var io = Mock{ .entries = &entries };
    for ([_]u64{ 0x3c5, 0x3cc }) |port|
        try std.testing.expectEqual(@as(?u8, 0xa5), legacyVgaIoTransaction(&entries, resource, port, 1, false, 0, &io));
    for ([_]u64{ 0x3c2, 0x3c4, 0x3c5 }) |port|
        try std.testing.expectEqual(@as(?u8, 0), legacyVgaIoTransaction(&entries, resource, port, 1, true, 255, &io));
    io.accesses = 0;
    for ([_]u64{ 0x60, 0x3bc, 0x3bf, 0x3c2, 0x3c4, 0x103cc }) |port|
        try std.testing.expectEqual(@as(?u8, null), legacyVgaIoTransaction(&entries, resource, port, 1, false, 0, &io));
    try std.testing.expectEqual(@as(?u8, null), legacyVgaIoTransaction(&entries, resource, 0x3cc, 1, true, 0, &io));
    try std.testing.expectEqual(@as(?u8, null), legacyVgaIoTransaction(&entries, resource, 0x3c4, 1, true, 256, &io));
    try std.testing.expectEqual(@as(?u8, null), legacyVgaIoTransaction(&entries, resource, 0x3cc, 2, false, 0, &io));
    for (0..7) |scenario| {
        entries[0] = base;
        io = .{ .entries = &entries };
        switch (scenario) {
            0 => entries[0].claimed = false,
            1 => entries[0].resource_id = resourceIdFromLocation(.{ .bus = 1, .device = 2, .function = 0 }),
            2 => entries[0].class_code = 0x030200,
            3 => io.command = 0,
            4 => io.header = 1,
            5 => io.identity_bad = true,
            6 => io.class_bad = true,
            else => unreachable,
        }
        try std.testing.expectEqual(@as(?u8, null), legacyVgaIoTransaction(&entries, entries[0].resource_id, 0x3cc, 1, false, 0, &io));
        try std.testing.expectEqual(@as(usize, 0), io.accesses);
    }
    entries[0] = base;
    entries[0].bars[0] = .{ .info = .{ .start = 0x3c0, .size = 16, .flags = bar_flag_io }, .low = 0x3c1, .high = 0 };
    io = .{ .entries = &entries };
    try std.testing.expectEqual(@as(?u8, null), legacyVgaIoTransaction(&entries, resource, 0x3cc, 1, false, 0, &io));
    entries[0].bars[0].?.info.start = 0x3000;
    entries[0].bars[0].?.low = 0x3001;
    io.bar_bad = true;
    try std.testing.expectEqual(@as(?u8, null), legacyVgaIoTransaction(&entries, resource, 0x3cc, 1, false, 0, &io));
    try std.testing.expectEqual(@as(usize, 0), io.accesses);
    io.bar_bad = false;
    try std.testing.expectEqual(@as(?u8, 0xa5), legacyVgaIoTransaction(&entries, resource, 0x3cc, 1, false, 0, &io));
    var pair = [_]DeviceApertures{ base, base };
    pair[1].resource_id = resourceIdFromLocation(.{ .bus = 0, .device = 3, .function = 0 });
    io = .{ .entries = &pair };
    for ([_]u32{ 0x030000, 0x000100, 0x060400 }) |class_code| {
        pair[1].class_code = class_code;
        io.forwarding = 8;
        try std.testing.expectEqual(@as(?u8, null), legacyVgaIoTransaction(&pair, resource, 0x3cc, 1, false, 0, &io));
    }
    try std.testing.expectEqual(@as(usize, 0), io.accesses);
    io.forwarding = 0;
    io.unrecorded_bridge_io = true;
    try std.testing.expectEqual(@as(?u8, null), legacyVgaIoTransaction(&pair, resource, 0x3cc, 1, false, 0, &io));
    try std.testing.expectEqual(@as(usize, 0), io.accesses);
    io.unrecorded_bridge_io = false;
    pair[0].bars[0] = .{ .info = .{ .start = 0x100000000, .size = 4096, .flags = bar_flag_mem | bar_flag_64bit }, .low = 4, .high = 1 };
    try std.testing.expectEqual(@as(?u8, 0xa5), legacyVgaIoTransaction(&pair, resource, 0x3cc, 1, false, 0, &io));
}

pub fn bootFunctionClaimed(index: usize) bool {
    return index >= device_apertures.len or device_apertures[index].claimed or device_apertures[index].bar_assignment_failed;
}

pub fn markBootFunctionClaimed(index: usize) void {
    std.debug.assert(index < device_apertures.len and !device_apertures[index].claimed);
    device_apertures[index].claimed = true;
}

pub fn bootFunctionAt(index: usize) ?BootFunction {
    if (index >= device_apertures.len) return null;
    const entry = device_apertures[index];
    const loc = locationFromResourceId(entry.resource_id) orelse return null;
    return .{
        .resource_id = entry.resource_id,
        .vendor_id = @truncate(entry.vendor_device),
        .device_id = @truncate(entry.vendor_device >> 16),
        .subsystem_id = entry.subsystem_id,
        .class_code = entry.class_code,
        .bus = loc.bus,
        .device = loc.device,
        .function = loc.function,
    };
}

/// Capture function identities and endpoint BARs before user drivers can enable bus mastering.
/// The table is sized by discovery, rather than truncating at the IRQ budget.
pub fn captureBootFunctions() bool {
    return captureBootFunctionsWith(NativeBootCapture, boot_scratch);
}

const NativeBootCapture = struct {
    const vendorId = readVendorId;
    const headerType = readHeaderType;
    const classCode = readClassCode;
    const capture = captureBarAperturesInto;
};

// The same ownership transaction is exercised without PCI I/O in host tests.
// Reader is compile-time selected: boot retains direct hardware calls, not a
// runtime callback layer. Only the serial pre-AP boot wrapper may call this.
fn captureBootFunctionsWith(comptime Reader: type, scratch: anytype) bool {
    var count: usize = 0;
    for (0..256) |bus| for (0..32) |device| {
        const first = Location{ .bus = @intCast(bus), .device = @intCast(device), .function = 0 };
        if (Reader.vendorId(first) == 0xffff) continue;
        const functions: usize = if ((Reader.headerType(first) & 0x80) != 0) 8 else 1;
        for (0..functions) |function| {
            const loc = Location{ .bus = @intCast(bus), .device = @intCast(device), .function = @intCast(function) };
            if (Reader.vendorId(loc) != 0xffff) count += 1;
        }
    };
    if (count == 0) {
        device_apertures = &.{};
        return true;
    }
    const size = std.math.mul(usize, count, @sizeOf(DeviceApertures)) catch return false;
    const allocation = scratch.reservePersistent(size) catch return false;
    var loan: boot_scratch.Borrow = .{};
    allocation.borrowInto(&loan) catch @panic("PCI catalog borrow rejected");
    var published = false;
    defer {
        if (!loan.ended) loan.end() catch @panic("PCI catalog borrow end rejected");
        if (!published) allocation.release() catch @panic("PCI catalog rollback rejected");
    }
    const storage = loan.bytes() catch @panic("PCI catalog view rejected");
    const entries: [*]DeviceApertures = @ptrCast(@alignCast(storage.ptr));
    const draft = entries[0..count];
    @memset(draft, .{});
    var index: usize = 0;
    for (0..256) |bus| for (0..32) |device| {
        const first = Location{ .bus = @intCast(bus), .device = @intCast(device), .function = 0 };
        if (Reader.vendorId(first) == 0xffff) continue;
        const functions: usize = if ((Reader.headerType(first) & 0x80) != 0) 8 else 1;
        for (0..functions) |function| {
            const loc = Location{ .bus = @intCast(bus), .device = @intCast(device), .function = @intCast(function) };
            if (Reader.vendorId(loc) == 0xffff) continue;
            if (index >= count or !Reader.capture(draft, resourceIdFromLocation(loc), index)) return false;
            index += 1;
        }
    };
    if (index != count) return false;
    loan.end() catch @panic("PCI catalog borrow end rejected");
    const catalog = allocation.publishPersistent() catch @panic("PCI catalog publication rejected");
    // Firmware capture is complete before clients can observe any catalog.
    device_apertures = @as([*]DeviceApertures, @ptrCast(@alignCast(catalog.ptr)))[0..count];
    published = true;
    return true;
}

fn TestBootCapture(comptime count: usize, comptime fail_index: ?usize) type {
    return struct {
        var expected: []DeviceApertures = &.{};
        var captures: usize = 0;
        var premature_publication: bool = false;

        fn vendorId(loc: Location) u16 {
            return if (loc.bus == 0 and loc.device < count and loc.function == 0) 0x1234 else 0xffff;
        }
        fn headerType(_: Location) u8 {
            return 0;
        }
        fn classCode(_: Location) u8 {
            return 0;
        }
        fn capture(draft: []DeviceApertures, resource_id: u64, index: usize) bool {
            captures += 1;
            if (device_apertures.ptr != expected.ptr or device_apertures.len != expected.len)
                premature_publication = true;
            if (fail_index == index) return false;
            draft[index].resource_id = resource_id;
            return true;
        }
    };
}

test "PCI empty boot capture leaves scratch untouched" {
    var buffer: [4096]u8 align(4096) = undefined;
    var owner: boot_scratch.Arena = .{};
    try owner.install(&buffer);
    const previous = device_apertures;
    defer device_apertures = previous;
    const Reader = TestBootCapture(0, null);
    try std.testing.expect(captureBootFunctionsWith(Reader, &owner));
    try std.testing.expectEqual(@as(usize, 0), device_apertures.len);
    try std.testing.expectEqual(@as(usize, 0), owner.used);
    try std.testing.expectEqual(@as(u64, 1), owner.next_id);
    try owner.seal();
}

test "PCI partial boot capture cancels draft without publication" {
    var buffer: [4096]u8 align(4096) = undefined;
    var owner: boot_scratch.Arena = .{};
    try owner.install(&buffer);
    var old: [1]DeviceApertures = .{.{ .resource_id = 71 }};
    const previous = device_apertures;
    device_apertures = &old;
    defer device_apertures = previous;
    const Reader = TestBootCapture(3, 1);
    Reader.expected = device_apertures;
    Reader.captures = 0;
    Reader.premature_publication = false;
    try std.testing.expect(!captureBootFunctionsWith(Reader, &owner));
    try std.testing.expectEqual(@as(usize, 2), Reader.captures);
    try std.testing.expect(!Reader.premature_publication);
    try std.testing.expect(device_apertures.ptr == old[0..].ptr);
    try std.testing.expectEqual(@as(u64, 71), device_apertures[0].resource_id);
    try std.testing.expectEqual(@as(usize, 0), owner.used);
    // seal rejects a leaked private record/loan, not just a nonzero cursor.
    try owner.seal();
}

test "PCI complete boot capture publishes only after all records" {
    var buffer: [8192]u8 align(4096) = undefined;
    var owner: boot_scratch.Arena = .{};
    try owner.install(&buffer);
    const previous = device_apertures;
    defer device_apertures = previous;
    const Reader = TestBootCapture(3, null);
    Reader.expected = device_apertures;
    Reader.captures = 0;
    Reader.premature_publication = false;
    try std.testing.expect(captureBootFunctionsWith(Reader, &owner));
    try std.testing.expectEqual(@as(usize, 3), Reader.captures);
    try std.testing.expect(!Reader.premature_publication);
    try std.testing.expectEqual(@as(usize, 3), device_apertures.len);
    for (device_apertures, 0..) |entry, index| {
        try std.testing.expectEqual(resourceIdFromLocation(.{ .bus = 0, .device = @intCast(index), .function = 0 }), entry.resource_id);
    }
    try std.testing.expect(owner.used > 0);
    const pointer = device_apertures.ptr;
    try owner.seal();
    // The real catalog lives in the prefix even when a future physical owner
    // overwrites every reclaimable page. Claim and lookup still use that view.
    try std.testing.expectEqual(@as(usize, 4096), owner.buffer.len);
    @memset(buffer[4096..], 0xdd);
    try std.testing.expect(device_apertures.ptr == pointer);
    try std.testing.expectEqual(@as(usize, 3), bootFunctionCount());
    try std.testing.expect(bootFunctionAt(2) != null);
    markBootFunctionClaimed(2);
    try std.testing.expect(bootFunctionClaimed(2));
}

test "PCI boot catalog reservation failure keeps existing publication" {
    var buffer: [4096]u8 align(4096) = undefined;
    var owner: boot_scratch.Arena = .{};
    try owner.install(&buffer);
    var old: [1]DeviceApertures = .{.{ .resource_id = 71 }};
    const previous = device_apertures;
    device_apertures = &old;
    defer device_apertures = previous;
    const Reader = TestBootCapture(32, null);
    Reader.expected = device_apertures;
    Reader.captures = 0;
    Reader.premature_publication = false;
    try std.testing.expect(!captureBootFunctionsWith(Reader, &owner));
    try std.testing.expectEqual(@as(usize, 0), Reader.captures);
    try std.testing.expect(device_apertures.ptr == old[0..].ptr);
    try std.testing.expectEqual(@as(usize, 0), owner.used);
    try std.testing.expectEqual(@as(u64, 1), owner.next_id);
    try owner.seal();
}

test "PCI catalog is not bounded by interrupt-route slots" {
    var entries: [9]DeviceApertures = [_]DeviceApertures{.{}} ** 9;
    const previous = device_apertures;
    device_apertures = entries[0..];
    defer device_apertures = previous;
    clearInterruptRoutes();
    defer clearInterruptRoutes();
    for (&entries, 0..) |*entry, index| {
        entry.resource_id = resourceIdFromLocation(.{
            .bus = 0,
            .device = @intCast(index),
            .function = 0,
        });
        entry.vendor_device = 0x0010_1b36;
    }
    try std.testing.expectEqual(@as(usize, 9), bootFunctionCount());
    try std.testing.expectEqual(entries[8].resource_id, bootFunctionAt(8).?.resource_id);
    try std.testing.expect(!bootFunctionClaimed(8));
    markBootFunctionClaimed(8);
    try std.testing.expect(bootFunctionClaimed(8));
    try std.testing.expect(ensureInterruptRoute(entries[8].resource_id));
    try std.testing.expect(interruptVectorBaseForResourceId(entries[8].resource_id) != null);
}

/// Boot-only read-only bound for a continuous DMA window. Do not size-probe
/// devices here: firmware may have left bus mastering enabled. Conservatively
/// exclude everything from each assigned memory BAR base upward. A BAR below
/// start makes the window empty (its extent is not proven disjoint).
/// Like firmware-assigned BAR publication, this assumes unassigned zero-base
/// BARs do not decode memory; it is not an arbitrary-firmware resource solver.
pub fn bootDmaWindowEnd(start: u64, ceiling: u64) u64 {
    const Reader = struct {
        fn read(_: @This(), loc: Location, offset: u8) u32 {
            return readConfigU32(loc, offset);
        }
    };
    var end = ceiling;
    var cursor = ecam_windows.head;
    while (cursor) |node| : (cursor = node.next) {
        const w = &node.window;
        const base = w.base + (@as(u64, w.bus_start) << 20);
        const last = w.base + ((@as(u64, w.bus_end) + 1) << 20) - 1;
        end = @import("iova.zig").exclude(start, end, base, last);
    }
    return bootDmaWindowEndWithReader(start, end, &.{}, Reader{});
}

fn bootDmaWindowEndWithReader(start: u64, ceiling: u64, windows: []const EcamWindow, reader: anytype) u64 {
    const exclude = @import("iova.zig").exclude;
    var end = ceiling;
    for (windows) |window| {
        const base = window.base + (@as(u64, window.bus_start) << 20);
        const last = window.base + ((@as(u64, window.bus_end) + 1) << 20) - 1;
        end = exclude(start, end, base, last);
    }
    for (0..256) |bus| {
        for (0..32) |device| {
            var loc = Location{ .bus = @intCast(bus), .device = @intCast(device), .function = 0 };
            if (@as(u16, @truncate(reader.read(loc, 0))) == 0xffff) continue;
            const functions: usize = if (@as(u8, @truncate(reader.read(loc, 0x0c) >> 16)) & 0x80 != 0) 8 else 1;
            for (0..functions) |function| {
                loc.function = @intCast(function);
                if (@as(u16, @truncate(reader.read(loc, 0))) == 0xffff) continue;
                const header = @as(u8, @truncate(reader.read(loc, 0x0c) >> 16)) & 0x7f;
                const bar_count: u8 = switch (header) {
                    0 => 6,
                    1 => 2,
                    else => return start, // CardBus/unknown windows unsupported.
                };
                var index: u8 = 0;
                while (index < bar_count) : (index += 1) {
                    const low = reader.read(loc, 0x10 + index * 4);
                    if (low == 0 or low & 1 != 0) continue;
                    const kind = (low >> 1) & 3;
                    var base: u64 = low & 0xfffffff0;
                    switch (kind) {
                        0 => {},
                        2 => {
                            if (index + 1 >= bar_count) return start;
                            index += 1;
                            base |= @as(u64, reader.read(loc, 0x10 + index * 4)) << 32;
                        },
                        else => return start,
                    }
                    if (base != 0) end = exclude(start, end, base, std.math.maxInt(u64));
                }
                const rom = reader.read(loc, if (header == 0) 0x30 else 0x38);
                const rom_base: u64 = rom & 0xfffff800;
                if (rom_base != 0) end = exclude(start, end, rom_base, std.math.maxInt(u64));
                if (header == 1) {
                    end = dmaBridgeWindowEnd(start, end, reader.read(loc, 0x20), 0, 0, false);
                    end = dmaBridgeWindowEnd(start, end, reader.read(loc, 0x24), reader.read(loc, 0x28), reader.read(loc, 0x2c), true);
                }
            }
        }
    }
    return end;
}

fn dmaBridgeWindowEnd(start: u64, end: u64, low: u32, base_high: u32, last_high: u32, prefetch: bool) u64 {
    const kind = low & 15;
    if (kind != ((low >> 16) & 15) or kind > @intFromBool(prefetch)) return start;
    var base = @as(u64, low & 0xfff0) << 16;
    var last = @as(u64, low & 0xfff00000) | 0xfffff;
    if (prefetch and kind == 1) {
        base |= @as(u64, base_high) << 32;
        last |= @as(u64, last_high) << 32;
    }
    // Base > limit is the architected disabled window encoding.
    return @import("iova.zig").exclude(start, end, base, last);
}

// A motherboard resource may share a page with other motherboard bytes,
// but never with an endpoint capability or a forwarded PCI window. The
// caller holds K; config_lock pins active decoding through the scalar read.
pub fn accessFirmwareMmio(addr: u64, width: u64, store: ?@import("user_copy.zig").FirmwareStore) ?u64 {
    const page = addr & ~@as(u64, 4095);
    const end = std.math.add(u64, page, 4096) catch return null;
    const flags = lockConfig();
    defer unlockConfig(flags);
    if (!pciDecodeRangeFreeLocked(page, end)) return null;
    return @import("user_copy.zig").accessFirmwareRegister(addr, width, store);
}

// The caller holds config_lock across both validation and its use of the
// range. A later BAR write or bridge reconfiguration invalidates this answer.
// The end is exclusive, including for a sub-page aperture.
fn pciDecodeRangeFreeLocked(page: u64, end: u64) bool {
    if (page < 4096 or page >= end) return false;
    for (gpio_windows[0..gpio_window_count]) |w| {
        if (w.start < end and page < w.start + w.bytes) return false;
    }
    var windows = ecam_windows.head;
    while (windows) |n| : (windows = n.next) {
        const w = n.window;
        if (page < w.base + ((@as(u64, w.bus_end) + 1) << 20) and
            w.base + (@as(u64, w.bus_start) << 20) < end) return false;
    }
    const io = NativeLegacyVgaIo{};
    for (device_apertures) |entry| {
        const loc = locationFromResourceId(entry.resource_id) orelse return false;
        if (io.readConfig(loc, 0, 4) != entry.vendor_device or io.readConfig(loc, 8, 4) >> 8 != entry.class_code) return false;
        const header = io.readConfig(loc, 0x0e, 1) & 0x7f;
        const slots: u32 = switch (header) { 0 => 6, 1 => 2, else => return false };
        var i: u32 = 0;
        while (i < slots) : (i += 1) {
            const raw = io.readConfig(loc, 0x10 + 4*i, 4);
            const captured = entry.bars[i];
            if (raw & 1 != 0) {
                if (captured) |bar| if (bar.low != raw) return false;
                continue;
            }
            if (raw == 0 and captured == null) continue;
            const is64 = raw & 6 == 4;
            if (raw & 6 != 0 and !is64) return false;
            if (is64 and i+1 >= slots) return false;
            const high = if (is64) io.readConfig(loc, 0x14 + 4*i, 4) else 0;
            if (is64) i += 1;
            if (captured) |bar| {
                if (!apertureMatches(bar, raw, high)) return false;
                const last = bar.info.end() orelse return false;
                if (bar.info.start < end and last >= page) return false;
            } else {
                // An unprobed bridge BAR has no reliable size. Only addresses
                // strictly below its current base are demonstrably disjoint.
                const base = (@as(u64, high) << 32) | (raw & 0xfffffff0);
                if ((is64 or page < (@as(u64, 1) << 32)) and base < end) return false;
            }
        }
        const rom = io.readConfig(loc, if (header == 0) 0x30 else 0x38, 4) & 0xfffff800;
        // Expansion ROMs decode only the low 32-bit address space. An
        // unknown ROM size cannot exclude an entire 64-bit root window.
        if (rom != 0 and page < (@as(u64, 1) << 32) and rom < end) return false;
        if (header == 1 and (dmaBridgeWindowEnd(page, end, io.readConfig(loc, 0x20, 4), 0, 0, false) != end or
            dmaBridgeWindowEnd(page, end, io.readConfig(loc, 0x24, 4), io.readConfig(loc, 0x28, 4),
                io.readConfig(loc, 0x2c, 4), true) != end)) return false;
    }
    return true;
}

/// Called once while boot owns the device, before exposing any device FD.
/// The capability grants these firmware-assigned apertures, not later BAR
/// addresses a client writes. There is no allocator or resource policy here.
fn captureBarAperturesInto(entries: []DeviceApertures, resource_id: u64, device_index: usize) bool {
    return captureBarAperturesIntoWith(NativeBarCapture, entries, resource_id, device_index);
}

const NativeBarCapture = struct {
    const read32 = readConfigU32;
    const read16 = readConfigU16;
    const headerType = readHeaderType;
    const probe = probeBarInfo;
};

fn captureBarAperturesIntoWith(comptime Io: type, entries: []DeviceApertures, resource_id: u64, device_index: usize) bool {
    const loc = locationFromResourceId(resource_id) orelse return false;
    if (device_index >= entries.len or entries[device_index].resource_id != 0) return false;
    var captured = DeviceApertures{
        .resource_id = resource_id,
        .vendor_device = Io.read32(loc, 0),
        // 0x2e is a subsystem ID only in the type-0 header. Bridge headers
        // reuse it for routing fields; do not publish those as identity.
        .subsystem_id = if ((Io.headerType(loc) & 0x7f) == 0) Io.read16(loc, 0x2e) else 0,
        .class_code = Io.read32(loc, 0x08) >> 8,
    };
    if (@as(u16, @truncate(captured.vendor_device)) == 0xffff) return false;
    if (captured.class_code >> 16 == 0x06) {
        // Bridges describe platform topology. Sizing their BARs would write
        // routing/configuration registers outside any endpoint ownership.
        // Publish identity only; CLAIM grants config_read, never control.
        entries[device_index] = captured;
        return true;
    }
    // ASLS names firmware-owned NVS outside PCI BAR decode. Preserve even a
    // zero boot value so a client cannot manufacture a mailbox after claim.
    if (captured.vendor_device == 0x9a498086 and captured.class_code == 0x030000 and
        loc.bus == 0 and loc.device == 2 and loc.function == 0)
        captured.intel_asls = Io.read32(loc, 0xfc);
    for (&captured.bars, 0..) |*entry, index| {
        const bar_index: u8 = @intCast(index);
        const info = Io.probe(loc, bar_index) orelse continue;
        entry.* = .{
            .info = info,
            .low = Io.read32(loc, 0x10 + bar_index * 4),
            .high = if ((info.flags & bar_flag_64bit) != 0) Io.read32(loc, 0x14 + bar_index * 4) else 0,
        };
    }
    entries[device_index] = captured;
    return true;
}

fn apertureMatches(aperture: BarAperture, low: u32, high: u32) bool {
    return aperture.low == low and ((aperture.info.flags & bar_flag_64bit) == 0 or aperture.high == high);
}

test "PCI boot bridge catalog captures host ISA and PCI bridges without configuration writes" {
    const Reader = struct {
        var probes: [4]usize = @splat(0);
        const classes = [_]u32{ 0x060000, 0x060100, 0x060400, 0x030000 };
        fn vendorId(loc: Location) u16 {
            return if (loc.bus == 0 and loc.device < 4 and loc.function == 0) 0x8086 else 0xffff;
        }
        fn headerType(loc: Location) u8 {
            return if (loc.device == 2) 1 else 0;
        }
        fn read32(loc: Location, offset: u8) u32 {
            return switch (offset) {
                0 => 0x12348086,
                8 => classes[loc.device] << 8,
                else => 0x80000000,
            };
        }
        fn read16(loc: Location, offset: u8) u16 {
            std.debug.assert(loc.device != 2 and offset == 0x2e);
            return 0x6140;
        }
        fn probe(loc: Location, index: u8) ?BarInfo {
            // A real BAR probe writes both Command and the BAR itself. The
            // metadata path must never reach this operation for any bridge.
            probes[loc.device] += 1;
            return if (index == 0) .{ .start = 0x80000000, .size = 0x1000, .flags = bar_flag_mem } else null;
        }
        fn capture(entries: []DeviceApertures, id: u64, index: usize) bool {
            return captureBarAperturesIntoWith(@This(), entries, id, index);
        }
    };
    var buffer: [8192]u8 align(4096) = undefined;
    var owner: boot_scratch.Arena = .{};
    try owner.install(&buffer);
    const previous = device_apertures;
    defer device_apertures = previous;
    Reader.probes = @splat(0);
    try std.testing.expect(captureBootFunctionsWith(Reader, &owner));
    try std.testing.expectEqual(@as(usize, 4), bootFunctionCount());
    for (0..3) |i| {
        try std.testing.expectEqual(Reader.classes[i], bootFunctionAt(i).?.class_code);
        try std.testing.expectEqual(@as(usize, 0), Reader.probes[i]);
        for (0..6) |bar| {
            try std.testing.expect(device_apertures[i].bars[bar] == null);
            try std.testing.expect(authorizedBarInfo(device_apertures[i].resource_id, @intCast(bar)) == null);
        }
    }
    try std.testing.expectEqual(@as(u16, 0), bootFunctionAt(2).?.subsystem_id);
    try std.testing.expectEqual(@as(u16, 0x6140), bootFunctionAt(0).?.subsystem_id);
    try std.testing.expectEqual(@as(usize, 6), Reader.probes[3]);
    try std.testing.expect(device_apertures[3].bars[0] != null);
    try owner.seal();
}

/// Prefer the upper aligned end of a 64-bit root window, above native DMA
/// apertures. Never reposition a firmware-assigned function on a retry.
pub fn prepareClaimWindow(index: usize, bar_index: u8, start: u64, bytes: u64) bool {
    if (bootFunctionClaimed(index) or bar_index >= 5 or start < (@as(u64, 1) << 32)) return false;
    const end = std.math.add(u64, start, bytes) catch return false;
    const bar = device_apertures[index].bars[bar_index] orelse return false;
    if (bar.info.start != 0) return true;
    const size = bar.info.size;
    if (size < 4096 or !std.math.isPowerOfTwo(size) or size > bytes) return false;
    const base = (end - size) & ~(size - 1);
    return base >= start and assignUnclaimedBar64(index, bar_index, base);
}

const AssignmentConfig = struct {
    loc: Location,

    pub fn read(self: @This(), offset: u8, width: u8) u32 {
        return readLegacyConfig(NativeConfigIo{}, self.loc, offset, width);
    }

    pub fn write(self: @This(), offset: u8, width: u8, value: u32) void {
        writeLegacyConfig(NativeConfigIo{}, self.loc, offset, width, value);
    }
};

/// Called by the trusted root-resource owner before a device FD is issued.
/// The caller must own and reserve the candidate inside its validated host
/// bridge window, excluding firmware reservations and outstanding leases.
/// K serializes claims. config_lock pins the final PCI decode check through
/// readback and publication. A failed rollback permanently excludes claims.
pub fn assignUnclaimedBar64(index: usize, bar_index: u8, base: u64) bool {
    if (bootFunctionClaimed(index) or bar_index >= 5) return false;
    // A device whose rollback failed may still respond at a partly written
    // address. No further allocations are provably disjoint this boot.
    for (device_apertures) |entry| if (entry.bar_assignment_failed) return false;
    const device = &device_apertures[index];
    const loc = locationFromResourceId(device.resource_id) orelse return false;
    const bar = if (device.bars[bar_index]) |*b| b else return false;
    if (loc.bus != 0 or bar.info.start != 0 or (bar.info.flags & (bar_flag_mem | bar_flag_64bit)) !=
        (bar_flag_mem | bar_flag_64bit)) return false;
    const end = std.math.add(u64, base, bar.info.size) catch return false;
    if (!@import("arch/x86_64/platform.zig").pciAssignmentRangeFree(base, bar.info.size)) return false;
    const dma = @import("iommu.zig");
    if (dma.deviceQuarantined(device.resource_id) or
        dma.physicalRangeQuarantined(base, @intCast(bar.info.size / 4096))) return false;
    // K excludes claims. Drain the translated domain before taking
    // config_lock: the IOMMU implementation acquires its own hardware lock.
    // Leave DMA disabled for the driver's normal admission sequence.
    const command = readConfigU16(loc, 4);
    if (command & 3 != 0) return false;
    if (command & 4 != 0) {
        dma.setDeviceDmaEnabled(device.resource_id, false) catch return false;
        writeConfigU16(loc, 4, command & ~@as(u16, 4));
        if (readConfigU16(loc, 4) != command & ~@as(u16, 4)) return false;
    }
    const flags = lockConfig();
    defer unlockConfig(flags);
    const io = AssignmentConfig{ .loc = loc };
    const offset = 0x10 + bar_index * 4;
    if (io.read(0, 4) != device.vendor_device or io.read(0x0e, 1) & 0x7f != 0 or
        io.read(offset, 4) != bar.low or io.read(offset + 4, 4) != bar.high or
        !pciDecodeRangeFreeLocked(base, end)) return false;
    @import("pci_bar_assignment.zig").program64(io, offset, bar.info.size, base) catch |err| {
        if (err == error.QuarantineRequired) device.bar_assignment_failed = true;
        return false;
    };
    bar.low = io.read(offset, 4);
    bar.high = io.read(offset + 4, 4);
    bar.info.start = base;
    root_bar_assigned = true;
    return true;
}

// After a root allocation all endpoint BARs must stay at their catalogued
// addresses. Linux probes all slots (including absent slots) before binding.
// Emulate the size readback without ever moving hardware decode. K serializes
// grant syscalls, the per-function probe latch, and initial publication.
fn clientBarMask(entry: *const DeviceApertures, slot: u3) u32 {
    if (entry.bars[slot]) |bar| {
        const attr: u32 = if (bar.info.flags & bar_flag_io != 0) 3 else 15;
        return (@as(u32, @truncate(~(bar.info.size - 1))) & ~attr) | (bar.low & attr);
    }
    if (slot > 0) {
        if (entry.bars[slot - 1]) |bar| {
            if (bar.info.flags & bar_flag_64bit != 0) return @truncate(~(bar.info.size - 1) >> 32);
        }
    }
    return 0;
}

/// A firmware pointer is not a BAR. The caller may copy the OpRegion bytes
/// only after proving each touched page is NVS and no device decodes it.
fn intelOpregionBaseLocked(resource: u64) ?u64 {
    const loc = locationFromResourceId(resource) orelse return null;
    const io = NativeLegacyVgaIo{};
    var base: u64 = 0;
    for (device_apertures) |entry| {
        if (entry.resource_id != resource or !entry.claimed) continue;
        base = entry.intel_asls orelse return null;
        if (io.readConfig(loc, 0, 4) != entry.vendor_device or
            io.readConfig(loc, 8, 4) >> 8 != entry.class_code or
            io.readConfig(loc, 0xfc, 4) != base) return null;
        break;
    }
    if (base == 0 or base & 3 != 0 or base + 8192 > 1 << 32) return null;
    const first_page = base & ~@as(u64, 4095);
    const pages_end = std.mem.alignForward(u64, base + 8192, 4096);
    if (!pciDecodeRangeFreeLocked(first_page, pages_end)) return null;
    return if (user_copy.validIntelOpregion(base)) base else null;
}

pub fn readIntelOpregion(resource: u64, offset: usize, bytes: []u8) bool {
    const size = @import("kernel_abi_root").fd_abi.intel_opregion_bytes;
    if (offset >= size or bytes.len > size - offset) return false;
    const flags = lockConfig();
    defer unlockConfig(flags);
    const base = intelOpregionBaseLocked(resource) orelse return false;
    var done: usize = 0;
    while (done < bytes.len) {
        const addr = base + offset + done;
        const count = @min(bytes.len - done, 4096 - (addr & 4095));
        if (!user_copy.readPhysicalBytes(addr, bytes[done..][0..count])) return false;
        done += count;
    }
    return true;
}

// The sandbox publishes on its own process identity, even when gpud retains
// a duplicate device descriptor. K serializes the publication and exit paths.
const IntelPublisher = struct { principal: u32, generation: u32, resource: u64 };
var intel_publisher: ?IntelPublisher = null;
var withdrawal_pending = false;

fn withdrawIntelOutputsLocked(resource: u64) bool {
    const base = intelOpregionBaseLocked(resource) orelse return false;
    if (!user_copy.publishIntelOutputs(base, std.mem.zeroes(IntelOutputs))) return false;
    intel_publisher = null;
    withdrawal_pending = false;
    return true;
}
const IntelOutputs = @import("kernel_abi_root").fd_abi.IntelOpregionOutputs;

pub fn publishIntelOutputs(resource: u64, principal: u32, generation: u32, outputs: IntelOutputs) bool {
    const flags = lockConfig();
    defer unlockConfig(flags);
    const owner = IntelPublisher{ .principal = principal, .generation = generation, .resource = resource };
    if (withdrawal_pending and !withdrawIntelOutputsLocked(intel_publisher.?.resource)) return false;
    if (intel_publisher) |current| {
        if (!std.meta.eql(owner, current)) return false;
    } else if (outputs.ready == 0) return true;
    const base = intelOpregionBaseLocked(resource) orelse return false;
    if (!user_copy.publishIntelOutputs(base, outputs)) return false;
    intel_publisher = if (outputs.ready != 0) owner else null;
    return true;
}

pub fn releaseIntelOutputs(principal: u32, generation: u32) void {
    const owner = intel_publisher orelse return;
    if (owner.principal != principal or owner.generation != generation) return;
    const flags = lockConfig();
    defer unlockConfig(flags);
    if (!withdrawIntelOutputsLocked(owner.resource)) {
        withdrawal_pending = true;
        @import("kernel_log.zig").write("pci: Intel OpRegion readiness withdrawal pending\n");
    }
}

pub fn readDeviceConfig(resource: u64, offset: u32, width: u32) ?u32 {
    const loc = locationFromResourceId(resource) orelse return null;
    if (!configAccessValid(loc, offset, width)) return null;
    if ((root_bar_assigned or gpio_window_count != 0) and offset >= 0x10 and offset < 0x28) {
        const slot: u3 = @intCast((offset - 0x10) / 4);
        for (device_apertures) |*entry| {
            if (entry.resource_id != resource) continue;
            if (entry.sizing_slots & (@as(u8, 1) << slot) != 0) {
                const mask = clientBarMask(entry, slot) >> @intCast((offset & 3) * 8);
                return switch (width) { 1 => mask & 255, 2 => mask & 65535, else => mask };
            }
            break;
        }
    }
    return readConfig(loc, offset, width);
}

fn preservesIntelAsls(boot: u32, live: u32, offset: u32, width: u32, value: u32) bool {
    const mask: u32 = switch (width) { 1 => 0xff, 2 => 0xffff, 4 => 0xffffffff, else => return false };
    return live == boot and ((boot >> @intCast((offset - 0xfc) * 8)) & mask) == (value & mask);
}

test "PCI Intel ASLS cannot be redirected through partial configuration writes" {
    const sample: u32 = 0x12345018;
    try std.testing.expect(preservesIntelAsls(sample, sample, 0xfc, 4, sample));
    try std.testing.expect(preservesIntelAsls(sample, sample, 0xfd, 1, 0x50));
    try std.testing.expect(!preservesIntelAsls(sample, sample, 0xfe, 2, 0));
    try std.testing.expect(!preservesIntelAsls(sample, sample ^ 1, 0xff, 1, 0x12));
}

pub fn writeDeviceConfig(resource: u64, offset: u32, width: u32, value: u32) bool {
    const loc = locationFromResourceId(resource) orelse return false;
    if (!configAccessValid(loc, offset, width)) return false;
    if (offset >= 0xfc and offset < 0x100) {
        for (device_apertures) |entry| {
            if (entry.resource_id != resource) continue;
            if (entry.intel_asls) |boot_asls| {
                const live = readConfig(loc, 0xfc, 4) orelse return false;
                return preservesIntelAsls(boot_asls, live, offset, width, value);
            }
            break;
        }
    }
    if (gpio_window_count != 0) {
        const header = readHeaderType(loc) & 0x7f;
        // Firmware reservations also exclude bridge forwarding and ROM
        // decode. A client may restore existing values but cannot redirect
        // an aperture into a live platform mapping.
        const rom: u32 = if (header == 1) 0x38 else 0x30;
        if ((header == 1 and offset < 0x34 and offset + width > 0x18) or
            (offset < rom + 4 and offset + width > rom))
            return (readConfig(loc, offset, width) orelse return false) == value;
    }
    if ((root_bar_assigned or gpio_window_count != 0) and offset >= 0x10 and offset < 0x28) {
        const slot: u3 = @intCast((offset - 0x10) / 4);
        const bit = @as(u8, 1) << slot;
        for (device_apertures) |*entry| {
            if (entry.resource_id != resource) continue;
            if (width == 4 and value == std.math.maxInt(u32)) {
                entry.sizing_slots |= bit;
                return true;
            }
            if ((readConfig(loc, offset, width) orelse return false) != value) return false;
            entry.sizing_slots &= ~bit;
            return true;
        }
        return false;
    }
    return writeConfig(loc, offset, width, value);
}

/// Live queries do not size-probe or temporarily disable a running device.
/// Relocation or replacement needs a new authorized device publication.
pub fn authorizedBarInfo(resource_id: u64, bar_index: u8) ?BarInfo {
    if (bar_index >= 6) return null;
    const loc = locationFromResourceId(resource_id) orelse return null;
    for (device_apertures) |*device| {
        if (device.resource_id != resource_id) continue;
        const aperture = device.bars[bar_index] orelse return null;
        if (readConfigU32(loc, 0) != device.vendor_device) return null;
        const low = readConfigU32(loc, 0x10 + bar_index * 4);
        const high = if ((aperture.info.flags & bar_flag_64bit) != 0) readConfigU32(loc, 0x14 + bar_index * 4) else 0;
        if (!apertureMatches(aperture, low, high)) return null;
        return aperture.info;
    }
    return null;
}

const config_address_port: u16 = 0xCF8;
const config_data_port: u16 = 0xCFC;

const owned_storage = @import("memory/owned_storage.zig");
pub const EcamWindow = struct {
    base: u64,
    segment: u16,
    bus_start: u8,
    bus_end: u8,

    pub fn address(self: EcamWindow, loc: Location, offset: u16) ?u64 {
        if (self.segment != 0 or loc.bus < self.bus_start or loc.bus > self.bus_end or
            loc.device >= 32 or loc.function >= 8 or offset >= 4096) return null;
        // MCFG bases correspond to bus zero even for nonzero starting buses.
        return self.base + (@as(u64, loc.bus) << 20) +
            (@as(u64, loc.device) << 15) + (@as(u64, loc.function) << 12) + offset;
    }
};
/// A validated MCFG view, borrowed only until the PCI catalog is built.
pub const EcamWindows = struct {
    bytes: []const u8,
    count: usize,
    pub fn windowAt(self: EcamWindows, index: usize) EcamWindow {
        const entry = self.bytes[index * 16 ..][0..16];
        return .{ .base = std.mem.readInt(u64, entry[0..8], .little), .segment = std.mem.readInt(u16, entry[8..10], .little), .bus_start = entry[10], .bus_end = entry[11] };
    }
};
const EcamNode = struct { next: ?*EcamNode = null, window: EcamWindow = undefined };
// Allocation granularity, not a catalog limit: every grant occupies one page,
// including owned_storage's header. Nodes stay stable; traversal allocates and
// validates nothing and uses no indirect calls after boot publication.
const ecam_nodes_per_page = blk: {
    @setEvalBranchQuota(10000);
    var n: usize = 1;
    while ((owned_storage.requiredPages(EcamNode, n + 1) catch unreachable) == 1) : (n += 1) {}
    break :blk n;
};
const EcamCatalog = struct {
    owner: owned_storage.Owner = .{},
    head: ?*EcamNode = null,
    initialized: bool = false,
    fn install(self: *EcamCatalog, parsed: EcamWindows, allocator: owned_storage.Allocator, mapper: anytype) !void {
        if (self.initialized) return error.InvalidState;
        var tx = owned_storage.Transaction.init(&self.owner, allocator);
        var committed = false;
        defer if (!committed) tx.rollback() catch @panic("ECAM draft rollback failed");
        var draft: ?*EcamNode = null;
        var link = &draft;
        var index: usize = 0;
        while (index < parsed.count) {
            const count = @min(ecam_nodes_per_page, parsed.count - index);
            const nodes = try tx.reserve(EcamNode, count, .replaceable);
            for (nodes) |*node| {
                node.* = .{ .window = parsed.windowAt(index) };
                link.* = node;
                link = &node.next;
                index += 1;
            }
        }
        // Reserve the entire catalog before changing mappings. No later OOM
        // can expose a truncated prefix. Mapping failures retain legacy config.
        var published: ?*EcamNode = null;
        link = &published;
        var cursor = draft;
        while (cursor) |node| {
            cursor = node.next;
            const w = &node.window;
            if (w.segment != 0 or !mapper.map(w.*)) continue;
            link.* = node;
            link = &node.next;
        }
        link.* = null;
        if (published == null) {
            self.initialized = true;
            return;
        }
        try tx.commit();
        committed = true;
        self.head = published;
        self.initialized = true;
    }
};
var ecam_windows: EcamCatalog = .{};
var config_lock: u8 = 0;
var config_record: lock_diagnostics.Record = .{};

pub fn parseMcfg(bytes: []const u8) ?EcamWindows {
    if (bytes.len < 44 or !std.mem.eql(u8, bytes[0..4], "MCFG")) return null;
    const length = std.mem.readInt(u32, bytes[4..8], .little);
    if (length < 44 or length > bytes.len or (length - 44) % 16 != 0) return null;
    var sum: u8 = 0;
    for (bytes[0..length]) |byte| sum +%= byte;
    if (sum != 0 or !std.mem.allEqual(u8, bytes[36..44], 0)) return null;
    const result = EcamWindows{ .bytes = bytes[44..length], .count = (length - 44) / 16 };
    var offset: usize = 44;
    while (offset < length) : (offset += 16) {
        const entry = bytes[offset..][0..16];
        const window = EcamWindow{
            .base = std.mem.readInt(u64, entry[0..8], .little),
            .segment = std.mem.readInt(u16, entry[8..10], .little),
            .bus_start = entry[10],
            .bus_end = entry[11],
        };
        if (window.base == 0 or (window.base & 0xfffff) != 0 or
            window.bus_start > window.bus_end or !std.mem.allEqual(u8, entry[12..16], 0)) return null;
        const span = (@as(u64, window.bus_end) + 1) << 20;
        const end, const overflow = @addWithOverflow(window.base, span);
        if (overflow != 0 or end > 0x0010_0000_0000_0000) return null;
        for (0..(offset - 44) / 16) |prior_index| {
            const prior = result.windowAt(prior_index);
            if (prior.segment == window.segment and prior.bus_start <= window.bus_end and
                window.bus_start <= prior.bus_end) return null;
            const start = window.base + (@as(u64, window.bus_start) << 20);
            const prior_start = prior.base + (@as(u64, prior.bus_start) << 20);
            const prior_end = prior.base + ((@as(u64, prior.bus_end) + 1) << 20);
            if (start < prior_end and prior_start < end) return null;
        }
    }
    return result;
}

pub fn initEcam(rsdp_paddr: u64) void {
    const log = @import("kernel_log.zig");
    if (ecam_windows.initialized) return;
    const bytes = acpi_tables.find(rsdp_paddr, "MCFG", 44) orelse {
        log.write("pci: ECAM unavailable reason=no-valid-MCFG\n");
        return;
    };
    const parsed = parseMcfg(bytes) orelse {
        log.write("pci: ECAM unavailable reason=invalid-MCFG-window\n");
        return;
    };
    const Mapper = struct {
        fn map(_: @This(), window: EcamWindow) bool {
            const address = window.base + (@as(u64, window.bus_start) << 20);
            const size = (@as(u64, window.bus_end) - window.bus_start + 1) << 20;
            const mapped = @import("arch/x86_64/platform.zig").mapBootMmioRange(address, size);
            log.writeFmt("pci: ECAM base=0x{x} segment={} buses={}-{} mapped_uc={}\n", .{ window.base, window.segment, window.bus_start, window.bus_end, mapped });
            return mapped;
        }
    };
    ecam_windows.install(parsed, @import("memory/identity_allocator.zig").allocator(@import("kernel_runtime.zig").global_free_list), Mapper{}) catch |err| {
        log.writeFmt("pci: ECAM unavailable reason=storage error={s}\n", .{@errorName(err)});
    };
}

fn ecamAddress(loc: Location, offset: u16) ?u64 {
    var cursor = ecam_windows.head;
    while (cursor) |node| : (cursor = node.next) {
        const window = &node.window;
        const address = window.address(loc, offset) orelse continue;
        // Only windows mapped UC before SMP startup are published here.
        return address;
    }
    return null;
}

pub fn configAccessValid(loc: Location, offset: u32, width: u32) bool {
    if (loc.device >= 32 or loc.function >= 8 or (width != 1 and width != 2 and width != 4)) return false;
    if (offset >= 4096 or offset % width != 0 or width > 4096 - offset) return false;
    return offset < 256 or ecamAddress(loc, @intCast(offset)) != null;
}

fn lockConfig() u64 {
    const flags = if (builtin.is_test) @as(u64, 0) else asm volatile ("pushfq; popq %[flags]; cli"
        : [flags] "=r" (-> u64),
        :
        : .{ .memory = true });
    lock_diagnostics.beforeAcquire(&config_record, .{ .class = .pci_config });
    while (@cmpxchgWeak(u8, &config_lock, 0, 1, .acquire, .monotonic) != null)
        std.atomic.spinLoopHint();
    lock_diagnostics.acquired(&config_record, .{ .class = .pci_config });
    return flags;
}

fn unlockConfig(flags: u64) void {
    lock_diagnostics.releasing(&config_record);
    @atomicStore(u8, &config_lock, 0, .release);
    if ((flags & (1 << 9)) != 0) asm volatile ("sti" ::: .{ .memory = true });
}

fn outl(port: u16, value: u32) void {
    asm volatile ("outl %[value], %[port]"
        :
        : [value] "{eax}" (value),
          [port] "{dx}" (port),
    );
}

fn inl(port: u16) u32 {
    var value: u32 = 0;
    asm volatile ("inl %[port], %[value]"
        : [value] "={eax}" (value),
        : [port] "{dx}" (port),
    );
    return value;
}

fn outw(port: u16, value: u16) void {
    asm volatile ("outw %[value], %[port]"
        :
        : [value] "{ax}" (value),
          [port] "{dx}" (port),
    );
}

fn inw(port: u16) u16 {
    return asm volatile ("inw %[port], %[value]"
        : [value] "={ax}" (-> u16),
        : [port] "{dx}" (port),
    );
}

fn outb(port: u16, value: u8) void {
    asm volatile ("outb %[value], %[port]"
        :
        : [value] "{al}" (value),
          [port] "{dx}" (port),
    );
}

fn inb(port: u16) u8 {
    return asm volatile ("inb %[port], %[value]"
        : [value] "={al}" (-> u8),
        : [port] "{dx}" (port),
    );
}

fn configAddress(loc: Location, offset: u8) u32 {
    return 0x8000_0000 |
        (@as(u32, loc.bus) << 16) |
        (@as(u32, loc.device) << 11) |
        (@as(u32, loc.function) << 8) |
        (@as(u32, offset) & 0xFC);
}

const NativeConfigIo = struct {
    fn read(_: @This(), port: u16, width: u32) u32 {
        return switch (width) {
            1 => inb(port),
            2 => inw(port),
            4 => inl(port),
            else => unreachable,
        };
    }
    fn write(_: @This(), port: u16, width: u32, value: u32) void {
        switch (width) {
            1 => outb(port, @truncate(value)),
            2 => outw(port, @truncate(value)),
            4 => outl(port, value),
            else => unreachable,
        }
    }
};

fn readLegacyConfig(io: anytype, loc: Location, offset: u8, width: u32) u32 {
    io.write(config_address_port, 4, configAddress(loc, offset));
    return io.read(config_data_port + (offset & 3), width);
}

fn writeLegacyConfig(io: anytype, loc: Location, offset: u8, width: u32, value: u32) void {
    io.write(config_address_port, 4, configAddress(loc, offset));
    // Command and Status share a DWORD, but Status contains W1C bits.
    // There is exactly one data write of the requested width, with no RMW.
    io.write(config_data_port + (offset & 3), width, value);
}

pub fn readConfig(loc: Location, offset: u32, width: u32) ?u32 {
    if (!configAccessValid(loc, offset, width)) return null;
    const flags = lockConfig();
    defer unlockConfig(flags);
    if (offset < 256) return readLegacyConfig(NativeConfigIo{}, loc, @intCast(offset), width);
    const address = ecamAddress(loc, @intCast(offset)) orelse return null;
    const borrow = (@import("arch/x86_64/platform.zig").kernelMmioBorrow(address, width) orelse unreachable);
    return readEcam(&borrow, width);
}

fn readEcam(borrow: *const mmio.Borrow, width: u32) u32 {
    return switch (width) {
        1 => borrow.read(u8, 0),
        2 => borrow.read(u16, 0),
        4 => borrow.read(u32, 0),
        else => unreachable,
    };
}

pub fn writeConfig(loc: Location, offset: u32, width: u32, value: u32) bool {
    if (!configAccessValid(loc, offset, width)) return false;
    const flags = lockConfig();
    defer unlockConfig(flags);
    if (offset < 256) {
        writeLegacyConfig(NativeConfigIo{}, loc, @intCast(offset), width, value);
    } else {
        const address = ecamAddress(loc, @intCast(offset)) orelse return false;
        const borrow = (@import("arch/x86_64/platform.zig").kernelMmioBorrow(address, width) orelse unreachable);
        writeEcam(&borrow, width, value);
    }
    return true;
}

fn writeEcam(borrow: *const mmio.Borrow, width: u32, value: u32) void {
    switch (width) {
        1 => borrow.write(u8, 0, @truncate(value)),
        2 => borrow.write(u16, 0, @truncate(value)),
        4 => borrow.write(u32, 0, value),
        else => unreachable,
    }
}

pub fn readConfigU32(loc: Location, offset: u8) u32 {
    return readConfig(loc, offset, 4) orelse std.math.maxInt(u32);
}

pub fn writeConfigU32(loc: Location, offset: u8, value: u32) void {
    std.debug.assert(writeConfig(loc, offset, 4, value));
}

pub fn readConfigU16(loc: Location, offset: u8) u16 {
    return @truncate(readConfig(loc, offset, 2) orelse std.math.maxInt(u16));
}

pub fn writeConfigU16(loc: Location, offset: u8, value: u16) void {
    std.debug.assert(writeConfig(loc, offset, 2, value));
}

pub fn readConfigU8(loc: Location, offset: u8) u8 {
    return @truncate(readConfig(loc, offset, 1) orelse std.math.maxInt(u8));
}

pub fn writeConfigU8(loc: Location, offset: u8, value: u8) void {
    std.debug.assert(writeConfig(loc, offset, 1, value));
}

pub fn readVendorId(loc: Location) u16 {
    return readConfigU16(loc, 0x00);
}

pub fn readDeviceId(loc: Location) u16 {
    return readConfigU16(loc, 0x02);
}

pub fn readSubsystemId(loc: Location) u16 {
    return readConfigU16(loc, 0x2E);
}

pub fn readRevisionId(loc: Location) u8 {
    return readConfigU8(loc, 0x08);
}

pub fn readProgIf(loc: Location) u8 {
    return readConfigU8(loc, 0x09);
}

pub fn readSubclass(loc: Location) u8 {
    return readConfigU8(loc, 0x0A);
}

pub fn readClassCode(loc: Location) u8 {
    return readConfigU8(loc, 0x0B);
}

pub fn readHeaderType(loc: Location) u8 {
    return readConfigU8(loc, 0x0E);
}

pub fn resourceIdFromLocation(loc: Location) u64 {
    return pci_resource_id_prefix |
        (@as(u64, loc.bus) << 16) |
        (@as(u64, loc.device) << 8) |
        @as(u64, loc.function);
}

pub fn locationFromResourceId(resource_id: u64) ?Location {
    if ((resource_id & pci_resource_id_mask) != pci_resource_id_prefix) return null;
    if ((resource_id & 0xff00_e0f8) != 0) return null;
    return .{
        .bus = @intCast((resource_id >> 16) & 0xff),
        .device = @intCast((resource_id >> 8) & 0xff),
        .function = @intCast(resource_id & 0xff),
    };
}

pub fn clearInterruptRoutes() void {
    @memset(interrupt_route_devices[0..], 0);
    @memset(interrupt_route_leases[0..], 0);
    @memset(interrupt_route_retired[0..], .{ 0, 0, 0, 0 });
    @memset(interrupt_route_no_pending_reuse[0..], 0);
}

pub fn registerInterruptRoute(resource_id: u64, device_index: usize) bool {
    if (locationFromResourceId(resource_id) == null or
        device_index >= interrupt_route_devices.len)
    {
        return false;
    }
    for (interrupt_route_devices, 0..) |device, index| {
        if (index != device_index and device == resource_id) return false;
    }
    const existing = interrupt_route_devices[device_index];
    if (existing != 0 and existing != resource_id) return false;
    interrupt_route_devices[device_index] = resource_id;
    return true;
}

/// Bootstrap holds K across lookup and commit. The caller never publishes
/// or drives a new interrupt during preflight; a failed preflight costs no slot.
pub fn unusedInterruptBlock(resource_id: u64) ?usize {
    if (interruptVectorBaseForResourceId(resource_id) != null) return null;
    for (interrupt_route_devices, 0..) |device, index| if (device == 0) return index;
    return null;
}

/// Assign a vector block only when a device actually derives an IRQ. PCI
/// discovery and Device FD creation must not consume this finite APIC budget.
pub fn ensureInterruptRoute(resource_id: u64) bool {
    if (locationFromResourceId(resource_id) == null) return false;
    if (interruptVectorBaseForResourceId(resource_id) != null) return true;
    for (interrupt_route_devices, 0..) |device, index| {
        if (device == 0) return registerInterruptRoute(resource_id, index);
    }
    return false;
}

pub fn interruptVectorBaseForResourceId(resource_id: u64) ?u8 {
    for (interrupt_route_devices, 0..) |device, index| {
        if (device != resource_id) continue;
        return interrupt_vector_base +
            @as(u8, @intCast(index)) * interrupt_vectors_per_device;
    }
    return null;
}

pub fn interruptRouteForVector(vector: u8) ?InterruptRoute {
    if (vector < interrupt_vector_base) return null;
    const offset: u16 = @as(u16, vector) - interrupt_vector_base;
    if (offset >= interrupt_vector_count) return null;
    const device_index: usize = offset / interrupt_vectors_per_device;
    const device = interrupt_route_devices[device_index];
    if (device == 0) return null;
    return .{
        .device = device,
        .entry = @intCast(offset % interrupt_vectors_per_device),
    };
}

const InterruptKind = @import("kernel_abi_root").capsule_abi.IrqKind;
pub const InterruptLeaseError = error{ Invalid, Unsupported, Busy, NotReady };

fn interruptEntryMask(kind: InterruptKind, entry: u32) ?u16 {
    return switch (kind) {
        .auto => if (entry == 0) std.math.maxInt(u16) else null,
        .msi, .msix => if (entry < interrupt_vectors_per_device)
            @as(u16, 1) << @as(u4, @intCast(entry))
        else
            null,
        .intx => null,
    };
}

const NativeInterruptIo = struct {
    fn waitMillis(_: @This(), ms: u32) bool {
        const hpet = @import("hpet.zig");
        const start = hpet.monotonicNs() orelse return false;
        const duration = @as(u64, ms) * 1_000_000;
        // A stopped clock must not hang owner teardown under KernelState.
        var polls: usize = 0;
        while (polls < 100_000_000) : (polls += 1) {
            const now = hpet.monotonicNs() orelse return false;
            if (now < start) return false;
            if (now - start >= duration) return true;
            std.atomic.spinLoopHint();
        }
        return false;
    }
    fn config(_: @This(), loc: Location, offset: u8, width: u32) ?u32 {
        return readConfig(loc, offset, width);
    }
    fn setConfig(_: @This(), loc: Location, offset: u8, width: u32, value: u32) bool {
        return writeConfig(loc, offset, width, value);
    }
    fn authorizedBar(_: @This(), loc: Location, bar: u8) ?BarInfo {
        return authorizedBarInfo(resourceIdFromLocation(loc), bar);
    }
    fn readWord(_: @This(), address: u64) ?u32 {
        return user_copy.readUncachedMmioU32(address);
    }
    fn writeWord(_: @This(), address: u64, value: u32) bool {
        return user_copy.writeUncachedMmioU32(address, value);
    }
    fn drain(_: @This(), first: u8, count: u8) bool {
        return @import("smp.zig").drainInterruptRange(first, count);
    }
};

fn interruptBarAddress(io: anytype, loc: Location, descriptor: u32, span: u64) ?u64 {
    const bar: u8 = @intCast(descriptor & 7);
    if (bar >= 6 or span == 0) return null;
    // Use the immutable capability aperture, including its live BAR identity
    // check. An uncached mapping alone grants no authority to this device.
    const aperture = io.authorizedBar(loc, bar) orelse return null;
    if ((aperture.flags & bar_flag_mem) == 0) return null;
    _ = aperture.end() orelse return null;
    const offset: u64 = descriptor & 0xfffffff8;
    // These are byte-exact PCI structures, not a page-rounded mapping grant.
    if (offset >= aperture.size or span > aperture.size - offset) return null;
    const address = std.math.add(u64, aperture.start, offset) catch return null;
    _ = std.math.add(u64, address, span - 1) catch return null;
    return address;
}

/// Mask and read back the physical source. Pending MSI/MSI-X bits are device
/// owned and read-only: they are checked, never cleared by a software counter.
/// GPU reset/source quiescence remains with the upstream driver/device owner.
const InterruptSourceState = struct {
    pending: bool,
    was_unmasked: bool,
    no_pending_proof: bool = false,
};

fn changeInterruptSourceMask(io: anytype, loc: Location, kind: InterruptKind, entry: u32, masked: bool) InterruptLeaseError!InterruptSourceState {
    if ((io.config(loc, 0x06, 2) orelse return error.Unsupported) & 0x10 == 0)
        return error.Unsupported;
    var cap: u8 = @truncate((io.config(loc, 0x34, 1) orelse return error.Unsupported) & 0xfc);
    var visited: u64 = 0;
    var found = false;
    var pending = false;
    var was_unmasked = false;
    while (cap != 0) {
        if (cap < 0x40 or cap > 0xf8) return error.Unsupported;
        const visit = @as(u64, 1) << @as(u6, @intCast(cap / 4));
        if ((visited & visit) != 0) return error.Unsupported;
        visited |= visit;
        const header = io.config(loc, cap, 4) orelse return error.Unsupported;
        const id: u8 = @truncate(header);
        const control: u16 = @truncate(header >> 16);
        if (id == 0x05 and (kind == .msi or kind == .auto)) {
            found = true;
            // MME, not MMC, selects the number of active messages: a device
            // capable of eight messages may still use one. Function-wide
            // Enable is a valid mask only for that single-message setting.
            // With no pending register, its route must never be reassigned
            // in this boot after the first owner has used it.
            if ((control & 0x100) == 0) {
                if (kind != .msi or entry != 0 or
                    ((control >> 1) & 7) > 5 or ((control >> 4) & 7) != 0)
                    return error.Unsupported;
                const next_control = if (masked) control & ~@as(u16, 1) else control | 1;
                if (!io.setConfig(loc, cap + 2, 2, next_control)) return error.Unsupported;
                const readback = io.config(loc, cap + 2, 2) orelse return error.Unsupported;
                if ((readback & 1) != (next_control & 1)) return error.NotReady;
                return .{ .pending = false, .was_unmasked = (control & 1) != 0, .no_pending_proof = true };
            }
            const messages = @as(u32, 1) << @as(u5, @intCast((control >> 1) & 7));
            if (messages > 32 or (kind != .auto and entry >= messages)) return error.Invalid;
            const mask: u32 = if (kind == .auto)
                if (messages == 32) std.math.maxInt(u32) else (@as(u32, 1) << @as(u5, @intCast(messages))) - 1
            else
                @as(u32, 1) << @as(u5, @intCast(entry));
            const offset: u8 = if ((control & 0x80) != 0) 16 else 12;
            if (@as(u16, cap) + offset + 8 > 256) return error.Unsupported;
            const old_mask = io.config(loc, cap + offset, 4) orelse return error.Unsupported;
            was_unmasked = was_unmasked or (old_mask & mask) == 0;
            const next_mask = if (masked) old_mask | mask else old_mask & ~mask;
            if (!io.setConfig(loc, cap + offset, 4, next_mask)) return error.Unsupported;
            if (((io.config(loc, cap + offset, 4) orelse return error.Unsupported) & mask) != (next_mask & mask))
                return error.NotReady;
            pending = pending or ((io.config(loc, cap + offset + 4, 4) orelse return error.Unsupported) & mask) != 0;
        } else if (id == 0x11 and (kind == .msix or kind == .auto)) {
            found = true;
            if (cap > 0xf4 or ((io.config(loc, 0x04, 2) orelse return error.Unsupported) & 2) == 0)
                return error.Unsupported;
            const entries: u32 = (control & 0x7ff) + 1;
            if (kind != .auto and entry >= entries) return error.Invalid;
            // Validate both complete structures before the first MMIO access.
            // A valid selected entry does not excuse an out-of-aperture table
            // or PBA advertised by malformed capability metadata.
            const table_bytes = @as(u64, entries) * 16;
            const pba_bytes = ((@as(u64, entries) + 63) / 64) * 8;
            const table = interruptBarAddress(io, loc, io.config(loc, cap + 4, 4) orelse return error.Unsupported, table_bytes) orelse return error.Unsupported;
            const pba = interruptBarAddress(io, loc, io.config(loc, cap + 8, 4) orelse return error.Unsupported, pba_bytes) orelse return error.Unsupported;
            const first = if (kind == .auto) 0 else entry;
            const end = if (kind == .auto) entries else entry + 1;
            var index = first;
            while (index < end) : (index += 1) {
                const address = std.math.add(u64, table, @as(u64, index) * 16 + 12) catch return error.Unsupported;
                const flags = io.readWord(address) orelse return error.Unsupported;
                was_unmasked = was_unmasked or (flags & 1) == 0;
                const next_flags = if (masked) flags | 1 else flags & ~@as(u32, 1);
                if (!io.writeWord(address, next_flags)) return error.Unsupported;
                if (((io.readWord(address) orelse return error.Unsupported) & 1) != (next_flags & 1)) return error.NotReady;
                const pending_address = std.math.add(u64, pba, @as(u64, index / 32) * 4) catch return error.Unsupported;
                const word = io.readWord(pending_address) orelse return error.Unsupported;
                pending = pending or (word & (@as(u32, 1) << @as(u5, @intCast(index & 31)))) != 0;
            }
        }
        cap = @truncate((header >> 8) & 0xfc);
    }
    if (!found) return error.Unsupported;
    return .{ .pending = pending, .was_unmasked = was_unmasked };
}

fn maskInterruptSource(io: anytype, loc: Location, kind: InterruptKind, entry: u32) InterruptLeaseError!bool {
    return (try changeInterruptSourceMask(io, loc, kind, entry, true)).pending;
}

fn acquireInterruptLease(io: anytype, resource_id: u64, kind: InterruptKind, entry: u32) InterruptLeaseError!void {
    const mask = interruptEntryMask(kind, entry) orelse return error.Invalid;
    const first = interruptVectorBaseForResourceId(resource_id) orelse return error.Invalid;
    const index = (first - interrupt_vector_base) / interrupt_vectors_per_device;
    // AUTO is a wildcard event observer used by native daemon wait loops.
    // The explicit MSI/MSI-X objects own hardware; an observer must neither
    // mask their live vectors nor reopen a retired generation on its own.
    if (kind == .auto) {
        if (interrupt_route_leases[index] == 0) return error.NotReady;
        return;
    }
    // Retiring a maskless MSI proves only that CPU delivery stopped. The
    // device may still hold an unobservable pending source, so a new owner
    // cannot take this vector without a separately attested device reset.
    if ((interrupt_route_leases[index] & mask) != 0) return error.Busy;
    if ((interrupt_route_no_pending_reuse[index] & mask) != 0)
        return error.NotReady;
    const loc = locationFromResourceId(resource_id) orelse return error.Invalid;
    // A failed close cannot be bypassed by deriving a different IRQ kind.
    // Retry the original physical source's quiescence before reusing its
    // vector; pending bits require actual driver reset/source completion.
    for (&interrupt_route_retired[index], 0..) |*retired, raw_kind| {
        const old_kind: InterruptKind = @enumFromInt(raw_kind);
        var retry = retired.* & mask;
        if (retry == 0) continue;
        if (old_kind == .auto) {
            if (try maskInterruptSource(io, loc, old_kind, 0)) return error.NotReady;
            if (!io.drain(first, interrupt_vectors_per_device)) return error.NotReady;
            if (try maskInterruptSource(io, loc, old_kind, 0)) return error.NotReady;
            retired.* = 0;
        } else {
            while (retry != 0) {
                const old_entry: u4 = @intCast(@ctz(retry));
                const bit = @as(u16, 1) << old_entry;
                if (try maskInterruptSource(io, loc, old_kind, old_entry)) return error.NotReady;
                if (!io.drain(first + old_entry, 1)) return error.NotReady;
                if (try maskInterruptSource(io, loc, old_kind, old_entry)) return error.NotReady;
                retired.* &= ~bit;
                retry &= ~bit;
            }
        }
    }
    if (try maskInterruptSource(io, loc, kind, entry)) return error.NotReady;
    const vector = first + @as(u8, @intCast(if (kind == .auto) 0 else entry));
    const count: u8 = if (kind == .auto) interrupt_vectors_per_device else 1;
    if (!io.drain(vector, count)) return error.NotReady;
    // Source remains masked throughout the CPU ACK barrier and publication.
    const final_mask = try changeInterruptSourceMask(io, loc, kind, entry, true);
    if (final_mask.pending) return error.NotReady;
    interrupt_route_leases[index] |= mask;
    if (final_mask.no_pending_proof)
        interrupt_route_no_pending_reuse[index] |= mask;
}

fn prepareInterruptLease(io: anytype, resource_id: u64, kind: InterruptKind, entry: u32) InterruptLeaseError!bool {
    if (kind == .auto) {
        try acquireInterruptLease(io, resource_id, kind, entry);
        return false;
    }
    const mask = interruptEntryMask(kind, entry) orelse return error.Invalid;
    const first = interruptVectorBaseForResourceId(resource_id) orelse return error.Invalid;
    const index = (first - interrupt_vector_base) / interrupt_vectors_per_device;
    if ((interrupt_route_leases[index] & mask) != 0) return error.Busy;
    if ((interrupt_route_no_pending_reuse[index] & mask) != 0)
        return error.NotReady;
    const loc = locationFromResourceId(resource_id) orelse return error.Invalid;
    interrupt_route_retired[index][@intFromEnum(kind)] |= mask;
    const prior = try changeInterruptSourceMask(io, loc, kind, entry, true);
    if (prior.pending) return error.NotReady;
    try acquireInterruptLease(io, resource_id, kind, entry);
    return prior.was_unmasked;
}

/// Returns whether the source was unmasked before registration. The caller
/// restores that state only after publishing the actual IRQ object.
const wired_platform = @import("platform_device.zig");

pub fn acquireInterruptRoute(resource_id: u64, kind: u2, entry: u32) InterruptLeaseError!bool {
    if (kind == @intFromEnum(InterruptKind.intx)) {
        if (entry != 0 or !wired_platform.acquireWired(resource_id)) return error.NotReady;
        return false;
    }
    if (wired_platform.wiredLine(resource_id) != null) return error.Unsupported;
    return prepareInterruptLease(NativeInterruptIo{}, resource_id, @enumFromInt(kind), entry);
}

fn restoreInterruptLeaseMask(io: anytype, resource_id: u64, irq_kind: InterruptKind, entry: u32, was_unmasked: bool) bool {
    if (!was_unmasked) return true;
    if (irq_kind == .auto) return false;
    const mask = interruptEntryMask(irq_kind, entry) orelse return false;
    const first = interruptVectorBaseForResourceId(resource_id) orelse return false;
    const index = (first - interrupt_vector_base) / interrupt_vectors_per_device;
    if ((interrupt_route_leases[index] & mask) != mask) return false;
    const loc = locationFromResourceId(resource_id) orelse return false;
    _ = changeInterruptSourceMask(io, loc, irq_kind, entry, false) catch return false;
    return true;
}

pub fn restoreInterruptRouteMask(resource_id: u64, kind: u2, entry: u32, was_unmasked: bool) bool {
    return restoreInterruptLeaseMask(NativeInterruptIo{}, resource_id, @enumFromInt(kind), entry, was_unmasked);
}

pub fn interruptRouteLeased(resource_id: u64, kind: u2, entry: u32) bool {
    if (kind != @intFromEnum(InterruptKind.msi) and kind != @intFromEnum(InterruptKind.msix)) return false;
    const mask = interruptEntryMask(@enumFromInt(kind), entry) orelse return false;
    const first = interruptVectorBaseForResourceId(resource_id) orelse return false;
    const index = (first - interrupt_vector_base) / interrupt_vectors_per_device;
    return (interrupt_route_leases[index] & mask) == mask;
}

fn quiesceInterruptLease(io: anytype, resource_id: u64, kind: InterruptKind, entry: u32) InterruptLeaseError!void {
    if (!interruptRouteLeased(resource_id, @intFromEnum(kind), entry)) return error.Invalid;
    const first = interruptVectorBaseForResourceId(resource_id).?;
    const loc = locationFromResourceId(resource_id) orelse return error.Invalid;
    // Failure may leave the source masked, but must not surrender its lease.
    // Pending device bits are never cleared in software on the owner's behalf.
    if (try maskInterruptSource(io, loc, kind, entry)) return error.NotReady;
    if (!io.drain(first + @as(u8, @intCast(entry)), 1)) return error.NotReady;
    if (try maskInterruptSource(io, loc, kind, entry)) return error.NotReady;
}

pub fn quiesceInterruptRoute(resource_id: u64, kind: u2, entry: u32) InterruptLeaseError!void {
    if (kind == @intFromEnum(InterruptKind.intx)) {
        if (entry != 0 or !wired_platform.quiesceWired(resource_id)) return error.NotReady;
        return;
    }
    return quiesceInterruptLease(NativeInterruptIo{}, resource_id, @enumFromInt(kind), entry);
}

/// No-fail commit after quiesce, with the global kernel-state lock retained.
/// The caller unpublishes and marks the shared object retired before this call.
pub fn commitInterruptRouteRetirement(resource_id: u64, kind: u2, entry: u32) void {
    if (kind == @intFromEnum(InterruptKind.intx)) {
        if (!wired_platform.releaseWired(resource_id, true)) unreachable;
        return;
    }
    std.debug.assert(interruptRouteLeased(resource_id, kind, entry));
    const mask = interruptEntryMask(@enumFromInt(kind), entry).?;
    const first = interruptVectorBaseForResourceId(resource_id).?;
    const index = (first - interrupt_vector_base) / interrupt_vectors_per_device;
    interrupt_route_retired[index][kind] |= mask;
    interrupt_route_leases[index] &= ~mask;
}

fn releaseInterruptLease(io: anytype, resource_id: u64, kind: InterruptKind, entry: u32) bool {
    const mask = interruptEntryMask(kind, entry) orelse return false;
    const first = interruptVectorBaseForResourceId(resource_id) orelse return false;
    const index = (first - interrupt_vector_base) / interrupt_vectors_per_device;
    if (kind == .auto) return true;
    if ((interrupt_route_leases[index] & mask) != mask) return false;
    interrupt_route_leases[index] &= ~mask;
    interrupt_route_retired[index][@intFromEnum(kind)] |= mask;
    const loc = locationFromResourceId(resource_id) orelse return false;
    _ = maskInterruptSource(io, loc, kind, entry) catch return false;
    const vector = first + @as(u8, @intCast(if (kind == .auto) 0 else entry));
    return io.drain(vector, if (kind == .auto) interrupt_vectors_per_device else 1);
}

pub fn releaseInterruptRoute(resource_id: u64, kind: u2, entry: u32) bool {
    if (kind == @intFromEnum(InterruptKind.intx))
        return entry == 0 and wired_platform.releaseWired(resource_id, false);
    return releaseInterruptLease(NativeInterruptIo{}, resource_id, @enumFromInt(kind), entry);
}

test "IRQ release masks source and pending MSI-X blocks same-vector reuse until reset" {
    const Fixture = struct {
        registers: [64]u32 = [_]u32{0} ** 64,
        table: [64]u32 = [_]u32{0} ** 64,
        pending: u32 = 0,
        drains: usize = 0,
        drain_ok: bool = true,
        mmio_available: bool = true,
        ignore_mask_write: bool = false,
        ignore_config_write: bool = false,
        pending_after_drain: u32 = 0,
        fail_mmio_after_drain: bool = false,
        mmio_reads: usize = 0,
        mmio_writes: usize = 0,
        bar_start: u64 = 0x1000,
        bar_size: u64 = 0x2000,
        drain_first: u8 = 0x53,
        fn config(self: *@This(), _: Location, offset: u8, width: u32) ?u32 {
            const word = self.registers[offset / 4] >> @as(u5, @intCast((offset & 3) * 8));
            return word & (if (width == 4) std.math.maxInt(u32) else (@as(u32, 1) << @as(u5, @intCast(width * 8))) - 1);
        }
        fn setConfig(self: *@This(), _: Location, offset: u8, width: u32, value: u32) bool {
            if (self.ignore_config_write) return true;
            const shift: u5 = @intCast((offset & 3) * 8);
            const mask: u32 = if (width == 4) std.math.maxInt(u32) else ((@as(u32, 1) << @as(u5, @intCast(width * 8))) - 1) << shift;
            self.registers[offset / 4] = (self.registers[offset / 4] & ~mask) | ((value << shift) & mask);
            return true;
        }
        fn authorizedBar(self: *@This(), _: Location, bar: u8) ?BarInfo {
            const live = @as(u64, self.registers[0x10 / 4]) |
                (@as(u64, self.registers[0x14 / 4]) << 32);
            if (bar != 0 or live != self.bar_start) return null;
            return .{ .start = self.bar_start, .size = self.bar_size, .flags = bar_flag_mem };
        }
        fn readWord(self: *@This(), address: u64) ?u32 {
            self.mmio_reads += 1;
            if (!self.mmio_available) return null;
            if (address == self.bar_start + 0x1000) return self.pending;
            if (address < self.bar_start or address >= self.bar_start + 0x100 or (address & 3) != 0) return null;
            return self.table[@intCast((address - self.bar_start) / 4)];
        }
        fn writeWord(self: *@This(), address: u64, value: u32) bool {
            self.mmio_writes += 1;
            if (self.ignore_mask_write) return true;
            // PBA is intentionally read-only, as on real MSI-X hardware.
            if (address < self.bar_start or address >= self.bar_start + 0x100 or (address & 3) != 0) return false;
            self.table[@intCast((address - self.bar_start) / 4)] = value;
            return true;
        }
        fn drain(self: *@This(), first: u8, count: u8) bool {
            if (first != self.drain_first or count != 1) return false;
            self.drains += 1;
            self.pending |= self.pending_after_drain;
            if (self.fail_mmio_after_drain) self.mmio_available = false;
            return self.drain_ok;
        }
    };
    clearInterruptRoutes();
    defer clearInterruptRoutes();
    const device = resourceIdFromLocation(.{ .bus = 0, .device = 3, .function = 0 });
    try std.testing.expect(registerInterruptRoute(device, 0));
    var fixture = Fixture{};
    fixture.registers[0x04 / 4] = 0x00100002; // capability list + Memory Enable
    fixture.registers[0x10 / 4] = 0x1000;
    fixture.registers[0x34 / 4] = 0x40;
    fixture.registers[0x40 / 4] = 0x800f0011; // enabled MSI-X, sixteen entries
    fixture.registers[0x44 / 4] = 0;
    fixture.registers[0x48 / 4] = 0x1000;
    // Malformed capability offsets/extent or a relocated BAR must fail before
    // even a read (and especially a mask write) reaches another MMIO region.
    const loc = locationFromResourceId(device).?;
    // Table/PBA offsets retain all 64 BAR bits; relocating the upper DWORD
    // must still be rejected before touching either MMIO structure.
    var high = fixture;
    high.bar_start = 0x380000000000;
    high.registers[0x10 / 4] = 0;
    high.registers[0x14 / 4] = 0x3800;
    try std.testing.expect(!try maskInterruptSource(&high, loc, .msix, 3));
    try std.testing.expectEqual(@as(u32, 1), high.table[15]);
    high.pending = 1 << 3;
    try std.testing.expect(try maskInterruptSource(&high, loc, .msix, 3));
    high.registers[0x14 / 4] = 0x3801;
    const reads_before_relocation = high.mmio_reads;
    const writes_before_relocation = high.mmio_writes;
    try std.testing.expectError(error.Unsupported, maskInterruptSource(&high, loc, .msix, 3));
    try std.testing.expectEqual(reads_before_relocation, high.mmio_reads);
    try std.testing.expectEqual(writes_before_relocation, high.mmio_writes);
    fixture.registers[0x10 / 4] = 0x3000;
    try std.testing.expectError(error.Unsupported, maskInterruptSource(&fixture, loc, .msix, 3));
    fixture.registers[0x10 / 4] = 0x1000;
    fixture.registers[0x44 / 4] = 0x1ff8; // first entry/full table extends past BAR
    try std.testing.expectError(error.Unsupported, maskInterruptSource(&fixture, loc, .msix, 3));
    fixture.registers[0x44 / 4] = 6; // invalid BIR
    try std.testing.expectError(error.Unsupported, maskInterruptSource(&fixture, loc, .msix, 3));
    fixture.registers[0x44 / 4] = 0;
    fixture.registers[0x48 / 4] = 0x2000; // PBA starts at aperture end
    try std.testing.expectError(error.Unsupported, maskInterruptSource(&fixture, loc, .msix, 3));
    fixture.registers[0x48 / 4] = 0x1000;
    fixture.bar_size = 0x1004; // byte tail is too short even inside its last page
    try std.testing.expectError(error.Unsupported, maskInterruptSource(&fixture, loc, .msix, 3));
    fixture.bar_size = 0x2000;
    fixture.registers[0x40 / 4] = 0x87ff0011; // full 2048-entry table will not fit
    try std.testing.expectError(error.Unsupported, maskInterruptSource(&fixture, loc, .msix, 3));
    fixture.registers[0x40 / 4] = 0x800f0011;
    try std.testing.expectEqual(@as(usize, 0), fixture.mmio_reads);
    try std.testing.expectEqual(@as(usize, 0), fixture.mmio_writes);
    try std.testing.expectError(error.NotReady, acquireInterruptLease(&fixture, device, .auto, 0));
    const was_unmasked = try prepareInterruptLease(&fixture, device, .msix, 3);
    try std.testing.expect(was_unmasked);
    try std.testing.expectEqual(@as(u32, 1), fixture.table[15] & 1);
    try std.testing.expect(restoreInterruptLeaseMask(&fixture, device, .msix, 3, was_unmasked));
    try std.testing.expectEqual(@as(u32, 0), fixture.table[15] & 1);
    const drains_before_observer = fixture.drains;
    try acquireInterruptLease(&fixture, device, .auto, 0);
    try std.testing.expect(releaseInterruptLease(&fixture, device, .auto, 0));
    try std.testing.expectEqual(drains_before_observer, fixture.drains);
    try std.testing.expectEqual(@as(u32, 0), fixture.table[15] & 1);
    try std.testing.expectError(error.Busy, acquireInterruptLease(&fixture, device, .msix, 3));
    // Explicit retirement's preparation preserves lease ownership on every
    // failure. Another derive cannot take it from the still-live IRQ object.
    fixture.mmio_available = false;
    try std.testing.expectError(error.Unsupported, quiesceInterruptLease(&fixture, device, .msix, 3));
    fixture.mmio_available = true;
    fixture.ignore_mask_write = true;
    try std.testing.expectError(error.NotReady, quiesceInterruptLease(&fixture, device, .msix, 3));
    fixture.ignore_mask_write = false;
    fixture.pending = 1 << 3;
    try std.testing.expectError(error.NotReady, quiesceInterruptLease(&fixture, device, .msix, 3));
    fixture.pending = 0;
    fixture.drain_ok = false;
    try std.testing.expectError(error.NotReady, quiesceInterruptLease(&fixture, device, .msix, 3));
    try std.testing.expect(interruptRouteLeased(device, @intFromEnum(InterruptKind.msix), 3));
    try std.testing.expectError(error.Busy, acquireInterruptLease(&fixture, device, .msix, 3));
    fixture.drain_ok = true;
    fixture.pending_after_drain = 1 << 3;
    try std.testing.expectError(error.NotReady, quiesceInterruptLease(&fixture, device, .msix, 3));
    try std.testing.expect(interruptRouteLeased(device, @intFromEnum(InterruptKind.msix), 3));
    fixture.pending_after_drain = 0;
    fixture.pending = 0;
    fixture.fail_mmio_after_drain = true;
    try std.testing.expectError(error.Unsupported, quiesceInterruptLease(&fixture, device, .msix, 3));
    try std.testing.expect(interruptRouteLeased(device, @intFromEnum(InterruptKind.msix), 3));
    fixture.fail_mmio_after_drain = false;
    fixture.mmio_available = true;
    try quiesceInterruptLease(&fixture, device, .msix, 3);
    commitInterruptRouteRetirement(device, @intFromEnum(InterruptKind.msix), 3);
    try std.testing.expect(!interruptRouteLeased(device, @intFromEnum(InterruptKind.msix), 3));
    try std.testing.expectError(error.Invalid, quiesceInterruptLease(&fixture, device, .msix, 3));
    try acquireInterruptLease(&fixture, device, .msix, 3);
    fixture.table[15] = 0; // Device owner enabled its installed handler.
    fixture.pending = 1 << 3;
    try std.testing.expect(releaseInterruptLease(&fixture, device, .msix, 3));
    try std.testing.expectError(error.NotReady, acquireInterruptLease(&fixture, device, .auto, 0));
    try std.testing.expectEqual(@as(u32, 1), fixture.table[15] & 1);
    try std.testing.expectError(error.NotReady, acquireInterruptLease(&fixture, device, .msix, 3));
    try std.testing.expectEqual(@as(u32, 1 << 3), fixture.pending);
    fixture.pending = 0; // Device reset/source quiescence, not a kernel PBA write.
    fixture.drain_ok = false;
    try std.testing.expectError(error.NotReady, acquireInterruptLease(&fixture, device, .msix, 3));
    fixture.drain_ok = true;
    try acquireInterruptLease(&fixture, device, .msix, 3);
    try std.testing.expect(releaseInterruptLease(&fixture, device, .msix, 3));
    try std.testing.expect(fixture.drains >= 4);

    // The same production lifecycle handles MSI's per-vector mask/pending
    // registers, and refuses a device which cannot provide that evidence.
    clearInterruptRoutes();
    try std.testing.expect(registerInterruptRoute(device, 0));
    fixture.registers[0x40 / 4] = 0x01050005; // MSI, four messages, per-vector mask
    fixture.registers[0x4c / 4] = 0;
    fixture.registers[0x50 / 4] = 0;
    const msi_unmasked = try prepareInterruptLease(&fixture, device, .msi, 3);
    try std.testing.expect(msi_unmasked);
    try std.testing.expectEqual(@as(u32, 1 << 3), fixture.registers[0x4c / 4]);
    try std.testing.expect(restoreInterruptLeaseMask(&fixture, device, .msi, 3, msi_unmasked));
    fixture.registers[0x50 / 4] = 1 << 3;
    try std.testing.expect(releaseInterruptLease(&fixture, device, .msi, 3));
    try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msi, 3));
    fixture.registers[0x50 / 4] = 0;
    _ = try prepareInterruptLease(&fixture, device, .msi, 3);
    try std.testing.expect(releaseInterruptLease(&fixture, device, .msi, 3));
    fixture.registers[0x40 / 4] = 0x00050005; // No per-vector mask support.
    try std.testing.expectError(error.Unsupported, prepareInterruptLease(&fixture, device, .msi, 3));
    // An unsupported multi-message request must not alter another owner's
    // function-wide MSI Enable bit.
    try std.testing.expectEqual(@as(u32, 0x00010000), fixture.registers[0x40 / 4] & 0x00010000);

    // Function-wide MSI Enable is a usable mask only for one message. Once
    // that route has existed, no pending register can prove safe reuse.
    clearInterruptRoutes();
    try std.testing.expect(registerInterruptRoute(device, 0));
    fixture = Fixture{ .drain_first = 0x50 };
    fixture.registers[0x04 / 4] = 0x00100002;
    fixture.registers[0x34 / 4] = 0x40;
    fixture.registers[0x40 / 4] = 0x00810005; // enabled, 64-bit, one MSI, no PVM
    const single_was_unmasked = try prepareInterruptLease(&fixture, device, .msi, 0);
    try std.testing.expect(single_was_unmasked);
    try std.testing.expectEqual(@as(u32, 0), fixture.registers[0x40 / 4] & 0x00010000);
    try std.testing.expect(fixture.drains > 0);
    try std.testing.expect(restoreInterruptLeaseMask(&fixture, device, .msi, 0, single_was_unmasked));
    try std.testing.expectEqual(@as(u32, 0x00010000), fixture.registers[0x40 / 4] & 0x00010000);
    try quiesceInterruptLease(&fixture, device, .msi, 0);
    try std.testing.expectEqual(@as(u32, 0), fixture.registers[0x40 / 4] & 0x00010000);
    commitInterruptRouteRetirement(device, @intFromEnum(InterruptKind.msi), 0);
    try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msi, 0));
    try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msix, 0));

    // Maximum capability is not active ownership. Cover both 32/64-bit
    // layouts and every valid MMC, including Tiger Lake's eight-message
    // capability, while MME selects only entry zero. Other control bits must
    // survive masking, and the no-pending tombstone still forbids reuse.
    for ([_]u16{ 0, 0x80 }) |address_mode| {
        for (0..6) |mmc| {
            clearInterruptRoutes();
            try std.testing.expect(registerInterruptRoute(device, 0));
            fixture = Fixture{ .drain_first = 0x50 };
            fixture.registers[0x04 / 4] = 0x00100002;
            fixture.registers[0x34 / 4] = 0x40;
            const control: u16 = address_mode | (@as(u16, @intCast(mmc)) << 1) | 1;
            const header = (@as(u32, control) << 16) | 0x0005;
            fixture.registers[0x40 / 4] = header;
            const cap_was_unmasked = try prepareInterruptLease(&fixture, device, .msi, 0);
            try std.testing.expect(cap_was_unmasked);
            try std.testing.expectEqual(header & ~@as(u32, 0x10000), fixture.registers[0x40 / 4]);
            try std.testing.expect(restoreInterruptLeaseMask(&fixture, device, .msi, 0, cap_was_unmasked));
            try std.testing.expectEqual(header, fixture.registers[0x40 / 4]);
            try quiesceInterruptLease(&fixture, device, .msi, 0);
            try std.testing.expectEqual(header & ~@as(u32, 0x10000), fixture.registers[0x40 / 4]);
            commitInterruptRouteRetirement(device, @intFromEnum(InterruptKind.msi), 0);
            try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msi, 0));
            try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msix, 0));
        }
    }
    // Reserved capabilities, active multi-message settings and nonzero
    // entries must fail before changing the function-wide Enable bit.
    for ([_]struct { control: u16, entry: u32 }{
        .{ .control = 0x008d, .entry = 0 }, // reserved MMC=6
        .{ .control = 0x008f, .entry = 0 }, // reserved MMC=7
        .{ .control = 0x0097, .entry = 0 }, // MMC=3, MME=1
        .{ .control = 0x00b7, .entry = 0 }, // MMC=3, MME=3
        .{ .control = 0x0087, .entry = 1 }, // one active message, wrong entry
    }) |rejected| {
        clearInterruptRoutes();
        try std.testing.expect(registerInterruptRoute(device, 0));
        fixture = Fixture{ .drain_first = 0x50 };
        fixture.registers[0x04 / 4] = 0x00100002;
        fixture.registers[0x34 / 4] = 0x40;
        const header = (@as(u32, rejected.control) << 16) | 0x0005;
        fixture.registers[0x40 / 4] = header;
        try std.testing.expectError(error.Unsupported, prepareInterruptLease(&fixture, device, .msi, rejected.entry));
        try std.testing.expectEqual(header, fixture.registers[0x40 / 4]);
        try std.testing.expectEqual(@as(usize, 0), fixture.drains);
    }

    // An implicit FD close after a partially completed native launch must
    // preserve the same tombstone as explicit retirement.
    clearInterruptRoutes();
    try std.testing.expect(registerInterruptRoute(device, 0));
    fixture.registers[0x40 / 4] = 0x00800005;
    _ = try prepareInterruptLease(&fixture, device, .msi, 0);
    try std.testing.expect(releaseInterruptLease(&fixture, device, .msi, 0));
    try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msi, 0));

    // Even if implicit close cannot confirm the MSI Enable write, the
    // route remains unusable by a later owner in this boot.
    clearInterruptRoutes();
    try std.testing.expect(registerInterruptRoute(device, 0));
    fixture.registers[0x40 / 4] = 0x00800005;
    _ = try prepareInterruptLease(&fixture, device, .msi, 0);
    fixture.registers[0x40 / 4] |= 0x00010000;
    fixture.ignore_config_write = true;
    try std.testing.expect(!releaseInterruptLease(&fixture, device, .msi, 0));
    try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msi, 0));

    // An incomplete CPU-side drain on implicit close has the same result.
    clearInterruptRoutes();
    try std.testing.expect(registerInterruptRoute(device, 0));
    fixture.ignore_config_write = false;
    fixture.registers[0x40 / 4] = 0x00800005;
    _ = try prepareInterruptLease(&fixture, device, .msi, 0);
    fixture.drain_ok = false;
    try std.testing.expect(!releaseInterruptLease(&fixture, device, .msi, 0));
    try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msi, 0));

    // Reject active multi-message operation and failed mask readback
    // before publishing any lease; the CPU barrier must also succeed.
    clearInterruptRoutes();
    try std.testing.expect(registerInterruptRoute(device, 0));
    fixture = Fixture{ .drain_first = 0x50 };
    fixture.registers[0x04 / 4] = 0x00100002;
    fixture.registers[0x34 / 4] = 0x40;
    fixture.registers[0x40 / 4] = 0x00970005; // eight capable, two enabled
    try std.testing.expectError(error.Unsupported, prepareInterruptLease(&fixture, device, .msi, 0));
    try std.testing.expectEqual(@as(u32, 0x00010000), fixture.registers[0x40 / 4] & 0x00010000);
    fixture.registers[0x40 / 4] = 0x00810005;
    fixture.ignore_config_write = true;
    try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msi, 0));
    try std.testing.expectEqual(@as(usize, 0), fixture.drains);
    fixture.ignore_config_write = false;
    fixture.drain_ok = false;
    try std.testing.expectError(error.NotReady, prepareInterruptLease(&fixture, device, .msi, 0));
    try std.testing.expect(!interruptRouteLeased(device, @intFromEnum(InterruptKind.msi), 0));
}

fn barSizeFromMask32(mask: u32) ?u64 {
    if (mask == 0) return null;
    const size = (~mask) +% 1;
    if (size == 0) return null;
    return @as(u64, size);
}

fn barSizeFromMask64(mask: u64) ?u64 {
    if (mask == 0) return null;
    const size = (~mask) +% 1;
    if (size == 0) return null;
    return size;
}

fn probeBarInfo(loc: Location, bar_index: u8) ?BarInfo {
    if (readVendorId(loc) == 0xFFFF) return null;
    const bar_count: u8 = switch (readHeaderType(loc) & 0x7f) {
        0 => 6,
        1 => 2,
        else => return null,
    };
    if (bar_index >= bar_count) return null;
    // Walk real low slots: a 64-bit BAR's high address DWORD can itself have
    // bits that look like a low BAR type, so examining only the previous slot
    // would reject an unrelated BAR following it.
    var preceding: u8 = 0;
    while (preceding < bar_index) {
        const low = readConfigU32(loc, 0x10 + preceding * 4);
        preceding += if ((low & 7) == 4) @as(u8, 2) else 1;
    }
    if (preceding != bar_index) return null;

    const bar_off: u8 = @intCast(0x10 + bar_index * 4);
    const original = readConfigU32(loc, bar_off);
    if (original == 0 or original == 0xFFFF_FFFF) return null;

    const command = readConfigU16(loc, 0x04);
    writeConfigU16(loc, 0x04, command & ~@as(u16, 0x3));
    defer writeConfigU16(loc, 0x04, command);

    if ((original & 0x1) != 0) {
        writeConfigU32(loc, bar_off, 0xFFFF_FFFC);
        const mask = readConfigU32(loc, bar_off) & 0xFFFF_FFFC;
        writeConfigU32(loc, bar_off, original);
        const size = barSizeFromMask32(mask) orelse return null;
        const start = @as(u64, original & 0xFFFF_FFFC);
        const info: BarInfo = .{ .start = start, .size = size, .flags = bar_flag_io };
        _ = info.end() orelse return null;
        return info;
    }

    const mem_type = (original >> 1) & 0x3;
    const prefetchable = (original & 0x8) != 0;
    if (mem_type == 0x2) {
        if (bar_index + 1 >= bar_count) return null;
        const original_high = readConfigU32(loc, bar_off + 4);
        writeConfigU32(loc, bar_off, 0xFFFF_FFFF);
        writeConfigU32(loc, bar_off + 4, 0xFFFF_FFFF);
        const mask_low = readConfigU32(loc, bar_off) & 0xFFFF_FFF0;
        const mask_high = readConfigU32(loc, bar_off + 4);
        writeConfigU32(loc, bar_off + 4, original_high);
        writeConfigU32(loc, bar_off, original);
        const mask = (@as(u64, mask_high) << 32) | @as(u64, mask_low);
        const size = barSizeFromMask64(mask) orelse return null;
        const start = (@as(u64, original_high) << 32) | @as(u64, original & 0xFFFF_FFF0);
        var flags = bar_flag_mem | bar_flag_64bit;
        if (prefetchable) flags |= bar_flag_prefetchable;
        const info: BarInfo = .{ .start = start, .size = size, .flags = flags };
        _ = info.end() orelse return null;
        return info;
    }

    if (mem_type != 0) return null;

    writeConfigU32(loc, bar_off, 0xFFFF_FFFF);
    const mask = readConfigU32(loc, bar_off) & 0xFFFF_FFF0;
    writeConfigU32(loc, bar_off, original);
    const size = barSizeFromMask32(mask) orelse return null;
    const start = @as(u64, original & 0xFFFF_FFF0);
    var flags = bar_flag_mem;
    if (prefetchable) flags |= bar_flag_prefetchable;
    const info: BarInfo = .{ .start = start, .size = size, .flags = flags };
    _ = info.end() orelse return null;
    return info;
}

test "PCI DMA boot scan skips upper BAR slots and clips ROM ECAM and unknown headers" {
    const Reader = struct {
        config: [64]u32 = @splat(0),
        fn read(self: @This(), loc: Location, offset: u8) u32 {
            if (loc.bus != 0 or loc.device != 0 or loc.function != 0) return 0xffffffff;
            return self.config[offset / 4];
        }
    };
    var reader = Reader{};
    reader.config[0] = 0x12348086;
    const start = 0x80000000;
    const end = 0xfee00000;
    // Unimplemented/zero-base slots do not constrain the platform window.
    try std.testing.expectEqual(@as(u64, end), bootDmaWindowEndWithReader(start, end, &.{}, reader));
    reader.config[4] = 0x0000000c;
    reader.config[5] = 0xa0000000; // High DWORD must not be parsed as a low BAR.
    try std.testing.expectEqual(@as(u64, end), bootDmaWindowEndWithReader(start, end, &.{}, reader));
    reader.config[6] = 0xc0000000;
    try std.testing.expectEqual(@as(u64, 0xc0000000), bootDmaWindowEndWithReader(start, end, &.{}, reader));
    reader.config[0x30 / 4] = 0xa0000001;
    try std.testing.expectEqual(@as(u64, 0xa0000000), bootDmaWindowEndWithReader(start, end, &.{}, reader));
    reader.config[0x30 / 4] = 0;
    const windows = [_]EcamWindow{.{ .base = 0xb0000000, .segment = 0, .bus_start = 0, .bus_end = 255 }};
    try std.testing.expectEqual(@as(u64, 0xb0000000), bootDmaWindowEndWithReader(start, end, &windows, reader));
    reader.config[6] = 0x40000000; // Unknown low BAR extent: fail closed.
    try std.testing.expectEqual(@as(u64, start), bootDmaWindowEndWithReader(start, end, &.{}, reader));
    reader.config[6] = 0xc0000002; // Unsupported memory type.
    try std.testing.expectEqual(@as(u64, start), bootDmaWindowEndWithReader(start, end, &.{}, reader));
    reader.config[6] = 0;
    reader.config[3] = 2 << 16; // CardBus windows are not implemented.
    try std.testing.expectEqual(@as(u64, start), bootDmaWindowEndWithReader(start, end, &.{}, reader));
}

test "PCI DMA boot scan leaves translated IOVAs below a UEFI GOP BAR" {
    const Reader = struct {
        fn read(_: @This(), loc: Location, offset: u8) u32 {
            if (loc.bus != 0 or loc.device != 1 or loc.function != 0)
                return 0xffffffff;
            return switch (offset) {
                0 => 0x11111234,
                0x10 => 0x80000000,
                else => 0,
            };
        }
    };
    const start = @import("iova.zig").window_start;
    try std.testing.expectEqual(@as(u64, 0x01000000), start);
    try std.testing.expectEqual(@as(u64, 0x80000000), bootDmaWindowEndWithReader(start, @import("iova.zig").window_ceiling, &.{}, Reader{}));
}

test "PCI DMA bridge windows clip 32-bit and 64-bit ranges and reject unknown types" {
    const start = 0x80000000;
    const end = 0xfee00000;
    try std.testing.expectEqual(@as(u64, 0xa0000000), dmaBridgeWindowEnd(start, end, 0xa0f0a000, 0, 0, false));
    try std.testing.expectEqual(@as(u64, end), dmaBridgeWindowEnd(start, end, 0x0000fff0, 0, 0, false));
    try std.testing.expectEqual(@as(u64, end), dmaBridgeWindowEnd(start, end, 0x00010001, 0x3800, 0x3800, true));
    try std.testing.expectEqual(@as(u64, start), dmaBridgeWindowEnd(start, end, 0xa0007000, 0, 0, false));
    try std.testing.expectEqual(@as(u64, start), dmaBridgeWindowEnd(start, end, 0xa000a001, 0, 0, true));
}

test "config address encoding" {
    const loc = Location{
        .bus = 0x12,
        .device = 0x03,
        .function = 0x04,
    };
    try std.testing.expectEqual(@as(u32, 0x8012_1C20), configAddress(loc, 0x20));
}

test "PCI subword command writes preserve neighboring W1C status and transaction width" {
    const Fixture = struct {
        latch: u32 = 0,
        command: u16 = 0,
        status: u16 = 0xf900,
        writes: u32 = 0,
        reads: u32 = 0,
        width: u32 = 0,

        fn read(self: *@This(), port: u16, width: u32) u32 {
            self.reads += 1;
            self.width = width;
            const value = @as(u32, self.command) | (@as(u32, self.status) << 16);
            return (value >> @as(u5, @intCast((port - config_data_port) * 8))) &
                (@as(u32, std.math.maxInt(u32)) >> @as(u5, @intCast(32 - width * 8)));
        }
        fn write(self: *@This(), port: u16, width: u32, value: u32) void {
            if (port == config_address_port) {
                self.latch = value;
                return;
            }
            self.writes += 1;
            self.width = width;
            const lane = port - config_data_port;
            var i: u32 = 0;
            while (i < width) : (i += 1) {
                const byte: u8 = @truncate(value >> @as(u5, @intCast(i * 8)));
                const target = lane + i;
                if (target < 2) {
                    const shift: u4 = @intCast(target * 8);
                    self.command = (self.command & ~(@as(u16, 255) << shift)) | (@as(u16, byte) << shift);
                } else {
                    self.status &= ~(@as(u16, byte) << @as(u4, @intCast((target - 2) * 8)));
                }
            }
        }
    };
    var fixture = Fixture{};
    const loc = Location{ .bus = 0, .device = 3, .function = 0 };
    writeLegacyConfig(&fixture, loc, 4, 2, 0x407);
    try std.testing.expectEqual(@as(u16, 0x407), fixture.command);
    try std.testing.expectEqual(@as(u16, 0xf900), fixture.status);
    try std.testing.expectEqual(@as(u32, 2), fixture.width);
    try std.testing.expectEqual(@as(u32, 0), fixture.reads);
    writeLegacyConfig(&fixture, loc, 4, 1, 3);
    try std.testing.expectEqual(@as(u16, 0x403), fixture.command);
    try std.testing.expectEqual(@as(u16, 0xf900), fixture.status);
    try std.testing.expectEqual(@as(u32, 1), fixture.width);
    try std.testing.expectEqual(@as(u32, 2), fixture.writes);
    try std.testing.expectEqual(@as(u32, 0xf900), readLegacyConfig(&fixture, loc, 6, 2));
    try std.testing.expectEqual(@as(u32, 2), fixture.width);
}

test "PCI config widths boundaries and resource identities are validated" {
    const loc = Location{ .bus = 255, .device = 31, .function = 7 };
    try std.testing.expect(configAccessValid(loc, 255, 1));
    try std.testing.expect(configAccessValid(loc, 254, 2));
    try std.testing.expect(configAccessValid(loc, 252, 4));
    for ([_][2]u32{ .{ 255, 2 }, .{ 254, 4 }, .{ 0, 3 }, .{ 0, 0 }, .{ 4096, 1 }, .{ 256, 4 } }) |request|
        try std.testing.expect(!configAccessValid(loc, request[0], request[1]));
    try std.testing.expect(locationFromResourceId(pci_resource_id_prefix | 0x2000) == null);
    try std.testing.expect(locationFromResourceId(pci_resource_id_prefix | 8) == null);
    try std.testing.expect(locationFromResourceId(pci_resource_id_prefix | 0x0100_0000) == null);
}

fn mcfgChecksum(bytes: []u8) void {
    bytes[9] = 0;
    var sum: u8 = 0;
    for (bytes) |byte| sum +%= byte;
    bytes[9] = 0 -% sum;
}

test "MCFG validates checksum ranges overlap and bus-zero-relative 4KiB ECAM addresses" {
    var bytes = [_]u8{0} ** 76;
    @memcpy(bytes[0..4], "MCFG");
    std.mem.writeInt(u32, bytes[4..8], 60, .little);
    std.mem.writeInt(u64, bytes[44..52], 0xe000_0000, .little);
    bytes[54] = 32;
    bytes[55] = 63;
    mcfgChecksum(bytes[0..60]);
    const window = parseMcfg(bytes[0..60]).?.windowAt(0);
    try std.testing.expectEqual(@as(?u64, 0xe20f_fffc), window.address(.{ .bus = 32, .device = 31, .function = 7 }, 4092));
    try std.testing.expect(window.address(.{ .bus = 31, .device = 0, .function = 0 }, 0) == null);
    try std.testing.expect(window.address(.{ .bus = 32, .device = 0, .function = 0 }, 4096) == null);
    bytes[9] +%= 1;
    try std.testing.expect(parseMcfg(bytes[0..60]) == null);
    mcfgChecksum(bytes[0..60]);
    bytes[55] = 31;
    mcfgChecksum(bytes[0..60]);
    try std.testing.expect(parseMcfg(bytes[0..60]) == null);
    bytes[55] = 63;
    std.mem.writeInt(u32, bytes[4..8], 76, .little);
    @memcpy(bytes[60..76], bytes[44..60]);
    mcfgChecksum(&bytes);
    try std.testing.expect(parseMcfg(&bytes) == null);
    bytes[68] = 1; // A distinct segment is not an overlapping bus identity.
    mcfgChecksum(&bytes);
    try std.testing.expect(parseMcfg(&bytes) == null); // But physical ECAM aliases still overlap.
    std.mem.writeInt(u64, bytes[60..68], 0xf000_0000, .little);
    mcfgChecksum(&bytes);
    try std.testing.expectEqual(@as(usize, 2), parseMcfg(&bytes).?.count);
}

test "ECAM accesses preserve byte word and DWORD widths at the extended boundary" {
    var bytes: [4096]u8 align(4096) = [_]u8{0xa5} ** 4096;
    writeEcam(&mmio.mappedAfterValidation(bytes[4092..].ptr, 4, .uc), 4, 0x1122_3344);
    try std.testing.expectEqual(@as(u32, 0x1122_3344), readEcam(&mmio.mappedAfterValidation(bytes[4092..].ptr, 4, .uc), 4));
    writeEcam(&mmio.mappedAfterValidation(bytes[4092..].ptr, 2, .uc), 2, 0x5566);
    try std.testing.expectEqual(@as(u32, 0x1122_5566), readEcam(&mmio.mappedAfterValidation(bytes[4092..].ptr, 4, .uc), 4));
    writeEcam(&mmio.mappedAfterValidation(bytes[4095..].ptr, 1, .uc), 1, 0x77);
    try std.testing.expectEqual(@as(u32, 0x77), readEcam(&mmio.mappedAfterValidation(bytes[4095..].ptr, 1, .uc), 1));
    try std.testing.expectEqual(@as(u32, 0x7722), readEcam(&mmio.mappedAfterValidation(bytes[4094..].ptr, 2, .uc), 2));
    try std.testing.expectEqual(@as(u8, 0xa5), bytes[4091]);
}

test "partial 64-bit BAR mappings stay in the authorized page aperture" {
    const info = BarInfo{ .start = 0x1_0000_0000, .size = 0x10000, .flags = bar_flag_mem | bar_flag_64bit };
    try std.testing.expectEqual(@as(?u64, 0x1_0000_3000), barMappingPaddr(info, 0x3000, 0x2000));
    try std.testing.expectEqual(@as(?u64, 0x1_0000_f000), barMappingPaddr(info, 0xf000, 0x1000));
    try std.testing.expect(barMappingPaddr(info, 0xf000, 0x2000) == null);
    try std.testing.expect(barMappingPaddr(info, 0x10000, 0x1000) == null);
    try std.testing.expect(barMappingPaddr(info, 1, 0x1000) == null);
    try std.testing.expect(barMappingPaddr(info, 0, 0) == null);
    try std.testing.expect(barMappingPaddr(.{ .start = 0x1000, .size = 4096, .flags = bar_flag_io }, 0, 4096) == null);
    try std.testing.expect(barMappingPaddr(.{ .start = std.math.maxInt(u64) - 4095, .size = 8192, .flags = bar_flag_mem }, 0, 4096) == null);
}

test "authorized BAR identity rejects low and high relocation without changing its aperture" {
    const aperture = BarAperture{
        .info = .{ .start = 0x1_8000_0000, .size = 0x10000, .flags = bar_flag_mem | bar_flag_64bit },
        .low = 0x8000_0004,
        .high = 1,
    };
    try std.testing.expect(apertureMatches(aperture, 0x8000_0004, 1));
    try std.testing.expect(!apertureMatches(aperture, 0x9000_0004, 1));
    try std.testing.expect(!apertureMatches(aperture, 0x8000_0004, 2));
    try std.testing.expect(!apertureMatches(aperture, 0x8000_000c, 1));
}

test "PCI resource id encodes location" {
    const loc = Location{ .bus = 1, .device = 2, .function = 3 };
    const decoded = locationFromResourceId(resourceIdFromLocation(loc)).?;
    try std.testing.expectEqual(loc.bus, decoded.bus);
    try std.testing.expectEqual(loc.device, decoded.device);
    try std.testing.expectEqual(loc.function, decoded.function);
    try std.testing.expectEqual(@as(?Location, null), locationFromResourceId(0x1001));
}

test "routed interrupt vectors preserve device and MSI-X entry" {
    clearInterruptRoutes();
    defer clearInterruptRoutes();

    const first = resourceIdFromLocation(.{ .bus = 0, .device = 3, .function = 0 });
    const second = resourceIdFromLocation(.{ .bus = 0, .device = 4, .function = 0 });
    try std.testing.expect(registerInterruptRoute(first, 0));
    try std.testing.expect(registerInterruptRoute(second, 1));
    try std.testing.expectEqual(@as(?u8, 0x50), interruptVectorBaseForResourceId(first));
    try std.testing.expectEqual(@as(?u8, 0x60), interruptVectorBaseForResourceId(second));
    try std.testing.expectEqual(
        InterruptRoute{ .device = second, .entry = 7 },
        interruptRouteForVector(0x67).?,
    );
    try std.testing.expectEqual(@as(?InterruptRoute, null), interruptRouteForVector(0x41));
    try std.testing.expectEqual(@as(?InterruptRoute, null), interruptRouteForVector(0xD0));
}

test "lock ordering PCI config actual leaf holds forbid IPI waiting" {
    if (!lock_diagnostics.enabled) return;
    const flags = lockConfig();
    try std.testing.expectEqual(lock_diagnostics.order.Class.pci_config, lock_diagnostics.testCpu().head.?.key.class);
    try std.testing.expectError(error.IpiWaitWithBlockingLock, lock_diagnostics.testCpu().assertCanWaitForIpi());
    unlockConfig(flags);
    lock_diagnostics.assertRootEmpty();
}

fn testMcfg(allocator: std.mem.Allocator, count: usize) ![]u8 {
    const bytes = try allocator.alloc(u8, 44 + count * 16);
    @memset(bytes, 0);
    @memcpy(bytes[0..4], "MCFG");
    std.mem.writeInt(u32, bytes[4..8], @intCast(bytes.len), .little);
    for (0..count) |index| {
        const entry = bytes[44 + index * 16 ..][0..16];
        std.mem.writeInt(u64, entry[0..8], 0x2000_0000 + (index / 256) * 0x1000_0000, .little);
        std.mem.writeInt(u16, entry[8..10], @intCast(index / 256), .little);
        entry[10] = @intCast(index % 256);
        entry[11] = entry[10];
    }
    var sum: u8 = 0;
    for (bytes) |b| sum +%= b;
    bytes[9] = 0 -% sum;
    return bytes;
}

test "MCFG former bounds and page grants publish only mapped windows" {
    const Mapper = struct {
        calls: *usize,
        fn map(self: @This(), window: EcamWindow) bool {
            self.calls.* += 1;
            return window.bus_start % 2 == 0;
        }
    };
    for ([_]usize{ 31, 32, 33, 256 }) |count| {
        const bytes = try testMcfg(std.testing.allocator, count);
        defer std.testing.allocator.free(bytes);
        const parsed = parseMcfg(bytes).?;
        try std.testing.expectEqual(count, parsed.count);
        try std.testing.expectEqual(@as(u8, @intCast(count - 1)), parsed.windowAt(count - 1).bus_start);
        var backend: owned_storage.TestAllocator = .{};
        defer backend.deinit();
        var catalog: EcamCatalog = .{};
        var calls: usize = 0;
        try catalog.install(parsed, backend.interface(), Mapper{ .calls = &calls });
        try std.testing.expectEqual(count, calls);
        try std.testing.expectEqual((count + ecam_nodes_per_page - 1) / ecam_nodes_per_page, backend.calls);
        try std.testing.expectEqual(@as(usize, 1), backend.last_pages);
        var node = catalog.head;
        var index: usize = 0;
        while (node) |entry| : (node = entry.next) {
            try std.testing.expectEqual(index, entry.window.bus_start);
            try std.testing.expectEqual(@as(?u64, 0x2000_0000 + index * 0x100000), entry.window.address(.{ .bus = @intCast(index), .device = 0, .function = 0 }, 0));
            index += 2;
        }
        try std.testing.expectEqual((count + 1) / 2 * 2, index);
        {
            // Exercise the actual config lookup across page-grant boundaries.
            const saved_head = ecam_windows.head;
            ecam_windows.head = catalog.head;
            defer ecam_windows.head = saved_head;
            const last: u8 = @intCast((count - 1) & ~@as(usize, 1));
            const loc = Location{ .bus = last, .device = 0, .function = 0 };
            try std.testing.expectEqual(@as(?u64, 0x2000_0000 + @as(u64, last) * 0x100000 + 256), ecamAddress(loc, 256));
            try std.testing.expect(configAccessValid(loc, 256, 4));
            if (count > 1) try std.testing.expect(ecamAddress(.{ .bus = 1, .device = 0, .function = 0 }, 256) == null);
        }
        // Test owner teardown excludes every reader before retiring its pages.
        catalog.head = null;
        var retire = owned_storage.Transaction.init(&catalog.owner, backend.interface());
        try retire.commit();
        try catalog.owner.reclaimRetiredAfterBorrowExclusion();
        try std.testing.expectEqual(@as(usize, 0), backend.active());
    }
}

test "ECAM reservation failure never maps or publishes a prefix and retains refused returns" {
    const bytes = try testMcfg(std.testing.allocator, 256);
    defer std.testing.allocator.free(bytes);
    const parsed = parseMcfg(bytes).?;
    const Mapper = struct {
        calls: *usize,
        fn map(self: @This(), _: EcamWindow) bool {
            self.calls.* += 1;
            return true;
        }
    };
    const pages = (parsed.count + ecam_nodes_per_page - 1) / ecam_nodes_per_page;
    for (1..pages + 1) |fail_at| {
        var backend = owned_storage.TestAllocator{ .fail_at = fail_at, .fail_return = true };
        defer backend.deinit();
        var catalog: EcamCatalog = .{};
        var calls: usize = 0;
        try std.testing.expectError(error.OutOfMemory, catalog.install(parsed, backend.interface(), Mapper{ .calls = &calls }));
        try std.testing.expectEqual(@as(usize, 0), calls);
        try std.testing.expect(catalog.head == null and !catalog.initialized);
        try std.testing.expectEqual(fail_at - 1, backend.active());
        try catalog.owner.retryUnpublished();
        try std.testing.expectEqual(fail_at - 1, backend.active());
        backend.fail_return = false;
        try catalog.owner.retryUnpublished();
        try std.testing.expect(catalog.owner.pending == null);
        try std.testing.expectEqual(@as(usize, 0), backend.active());
    }
}

test "ECAM all mapping failures publish no windows and retain refused draft returns" {
    const bytes = try testMcfg(std.testing.allocator, 256);
    defer std.testing.allocator.free(bytes);
    const Mapper = struct {
        fn map(_: @This(), _: EcamWindow) bool {
            return false;
        }
    };
    var backend = owned_storage.TestAllocator{ .fail_return = true };
    defer backend.deinit();
    var catalog: EcamCatalog = .{};
    try catalog.install(parseMcfg(bytes).?, backend.interface(), Mapper{});
    try std.testing.expect(catalog.initialized and catalog.head == null);
    try std.testing.expect(catalog.owner.pending != null);
    try std.testing.expectEqual(backend.calls, backend.active());
    try catalog.owner.retryUnpublished();
    try std.testing.expectEqual(backend.calls, backend.active());
    backend.fail_return = false;
    try catalog.owner.retryUnpublished();
    try std.testing.expect(catalog.owner.pending == null);
    try std.testing.expectEqual(@as(usize, 0), backend.active());
}

/// Caller excludes every surviving authority that can enable BME, including
/// config_write, and holds that exclusion through ledger withdrawal. A clear
/// BME bit alone is not a drain proof for conventional PCI or failed config IO.
pub const BypassDmaTest = if (@import("builtin").is_test) struct {
    pub var stop: ?*const fn (u64) bool = null;
} else struct {};
pub fn stopBypassDma(resource_id: u64) bool {
    const loc = locationFromResourceId(resource_id) orelse return false;
    if (@import("builtin").is_test) return if (BypassDmaTest.stop) |stop| stop(resource_id) else false;
    return stopBypassDmaWith(NativeInterruptIo{}, loc);
}

fn stopBypassDmaWith(io: anytype, loc: Location) bool {
    const command = io.config(loc, 4, 2) orelse return false;
    if (command == 0xffff or !io.setConfig(loc, 4, 2, command & ~@as(u32, 4))) return false;
    const readback = io.config(loc, 4, 2) orelse return false;
    if (readback == 0xffff or readback & 4 != 0) return false;
    const status = io.config(loc, 6, 2) orelse return false;
    if (status == 0xffff or status & 0x10 == 0) return false;
    const header = io.config(loc, 0x0e, 1) orelse return false;
    if (header & 0x7f > 1) return false;
    var cap = io.config(loc, 0x34, 1) orelse return false;
    var seen: u64 = 0;
    while (cap != 0) {
        if (cap < 0x40 or cap > 0xfc or cap & 3 != 0) return false;
        const bit = @as(u64, 1) << @as(u6, @intCast(cap / 4));
        if (seen & bit != 0) return false;
        seen |= bit;
        const entry = io.config(loc, @intCast(cap), 2) orelse return false;
        if (entry & 0xff == 0x10) {
            if (cap > 0xf4) return false;
            // Same bounded retry schedule as Linux pci_wait_for_pending:
            // immediate, 100ms, 200ms, 400ms. Never clear the device-owned TP.
            for ([_]u32{ 0, 100, 200, 400 }) |ms| {
                if (ms != 0 and !io.waitMillis(ms)) return false;
                const state = io.config(loc, @intCast(cap + 0x0a), 2) orelse return false;
                if (state == 0xffff) return false;
                if (state & 0x20 == 0) return true;
            }
            return false;
        }
        cap = (entry >> 8) & 0xff;
    }
    // No portable bound proves that conventional PCI bridges have drained
    // posted DMA merely because a software delay elapsed. Retain the PFNs.
    return false;
}

test "MMIO overlay PCI bypass DMA stop requires BME readback and bounded TP completion" {
    const Io = struct {
        command: u32 = 7,
        status: u32 = 0x10,
        capability: u32 = 0x10,
        pending: bool = true,
        clear_after: usize = 0,
        waits: usize = 0,
        milliseconds: u32 = 0,
        ignore_write: bool = false,
        fn config(self: *@This(), _: Location, offset: u8, _: u32) ?u32 {
            return switch (offset) {
                4 => self.command,
                6 => self.status,
                0x0e => 0,
                0x34 => 0x40,
                0x40 => self.capability,
                0x4a => if (self.pending) 0x20 else 0,
                else => null,
            };
        }
        fn setConfig(self: *@This(), _: Location, offset: u8, width: u32, value: u32) bool {
            std.debug.assert(offset == 4 and width == 2);
            if (!self.ignore_write) self.command = value;
            return true;
        }
        fn waitMillis(self: *@This(), ms: u32) bool {
            std.debug.assert(self.command & 4 == 0);
            self.waits += 1;
            self.milliseconds += ms;
            if (self.clear_after != 0 and self.waits == self.clear_after) self.pending = false;
            return true;
        }
    };
    const loc = Location{ .bus = 0, .device = 2, .function = 0 };
    var ready = Io{ .clear_after = 2 };
    try std.testing.expect(stopBypassDmaWith(&ready, loc));
    try std.testing.expectEqual(@as(u32, 3), ready.command);
    try std.testing.expectEqual(@as(u32, 300), ready.milliseconds);
    var timeout = Io{};
    try std.testing.expect(!stopBypassDmaWith(&timeout, loc));
    try std.testing.expectEqual(@as(u32, 700), timeout.milliseconds);
    var ignored = Io{ .ignore_write = true, .pending = false };
    try std.testing.expect(!stopBypassDmaWith(&ignored, loc));
    var conventional = Io{ .status = 0, .pending = false };
    try std.testing.expect(!stopBypassDmaWith(&conventional, loc));
    try std.testing.expectEqual(@as(u32, 3), conventional.command);
    var cycle = Io{ .capability = 0x4001 };
    try std.testing.expect(!stopBypassDmaWith(&cycle, loc));
}
