//! Program an unassigned endpoint BAR after the resource owner reserves its
//! address range. The owner holds its catalog and PCI configuration locks
//! throughout, and publishes the aperture only on success.
const std = @import("std");

pub const Error = error{ InvalidRange, DeviceBusy, ReadbackFailed, QuarantineRequired };

pub fn program64(io: anytype, low_offset: u8, bytes: u64, base: u64) Error!void {
    if (low_offset < 0x10 or low_offset > 0x20 or low_offset % 4 != 0 or
        bytes < 4096 or !std.math.isPowerOfTwo(bytes) or base == 0 or base % bytes != 0 or
        base > std.math.maxInt(u64) - (bytes - 1)) return error.InvalidRange;
    const attr = io.read(low_offset, 4);
    const high = low_offset + 4;
    // A running bus master must be quiesced by its owner. A partially
    // programmed 64-bit address must never be visible to the decoder.
    if (io.read(4, 2) & 7 != 0 or (attr != 4 and attr != 12) or io.read(high, 4) != 0)
        return error.DeviceBusy;
    const upper: u32 = @truncate(base >> 32);
    const lower = @as(u32, @truncate(base)) | attr;
    io.write(high, 4, upper);
    io.write(low_offset, 4, lower);
    if (io.read(low_offset, 4) == lower and io.read(high, 4) == upper) return;
    io.write(high, 4, 0);
    io.write(low_offset, 4, attr);
    // On failed rollback the caller must retain the reservation and deny
    // further claims. Command decoding remains disabled on every exit.
    if (io.read(low_offset, 4) != attr or io.read(high, 4) != 0)
        return error.QuarantineRequired;
    return error.ReadbackFailed;
}

const Fixture = struct {
    command: u32 = 0,
    low: u32 = 4,
    high: u32 = 0,
    reject_low: bool = false,
    stuck_high: bool = false,
    writes: usize = 0,

    fn read(self: *@This(), offset: u8, _: u8) u32 {
        return switch (offset) {
            4 => self.command,
            0x10 => self.low,
            0x14 => self.high,
            else => unreachable,
        };
    }

    fn write(self: *@This(), offset: u8, _: u8, value: u32) void {
        self.writes += 1;
        if (offset == 0x10) {
            if (!self.reject_low) self.low = value;
        } else if (offset == 0x14) {
            if (value != 0 or !self.stuck_high) self.high = value;
        } else unreachable;
    }
};

test "PCI 64-bit BAR readback and rollback" {
    const base = 0x1234567000;
    var ok = Fixture{};
    try program64(&ok, 0x10, 4096, base);
    try std.testing.expectEqual(@as(u32, 0x12), ok.high);
    try std.testing.expectEqual(@as(u32, 0x34567004), ok.low);
    var refused = Fixture{ .reject_low = true };
    try std.testing.expectError(error.ReadbackFailed, program64(&refused, 0x10, 4096, base));
    try std.testing.expectEqual(@as(u32, 0), refused.high);
    var stuck = Fixture{ .reject_low = true, .stuck_high = true };
    try std.testing.expectError(error.QuarantineRequired, program64(&stuck, 0x10, 4096, base));
}

test "PCI 64-bit BAR rejects active or assigned devices and misaligned ranges before writes" {
    for ([_]Fixture{ .{ .command = 4 }, .{ .command = 2 }, .{ .low = 0x1004 }, .{ .high = 1 } }) |item| {
        var io = item;
        try std.testing.expectError(error.DeviceBusy, program64(&io, 0x10, 4096, 0x10000));
        try std.testing.expectEqual(@as(usize, 0), io.writes);
    }
    var io = Fixture{};
    try std.testing.expectError(error.InvalidRange, program64(&io, 0x10, 4096, 0x11001));
    try std.testing.expectEqual(@as(usize, 0), io.writes);
}
