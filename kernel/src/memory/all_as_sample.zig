//! Pure observation state; no ownership or lock decisions depend on it.
const std = @import("std");
pub const Key = struct { pc: usize, up: usize, thread: usize, principal: u64, syscall: u64 };
pub const mixed = std.math.maxInt(u64) - 1;
pub const Sample = struct {
    key: ?Key = null,
    start: u64 = 0,
    count: u64 = 0,

    pub fn mergeContext(self: *Sample, key: Key) void {
        // Different callers and contexts share a fixed CPU-local window.
        // Do not let that alternation reset throttling and flood the ring.
        const stored = &self.key.?;
        if (stored.pc != key.pc) stored.pc = @intCast(mixed);
        if (stored.up != key.up) stored.up = @intCast(mixed);
        if (stored.thread != key.thread) stored.thread = @intCast(mixed);
        if (stored.principal != key.principal) stored.principal = mixed;
        if (stored.syscall != key.syscall) stored.syscall = mixed;
    }
    pub fn due(self: Sample, now: u64, hz: u64) bool {
        return self.key != null and hz != 0 and @as(u128, now -% self.start) >= hz;
    }
    pub fn reset(self: *Sample, key: Key, now: u64) void {
        self.* = .{ .key = key, .start = now };
    }
};

test "all-AS fixed window survives caller switches, wrap and unknown frequency" {
    const key = Key{ .pc = 1, .up = 2, .thread = 3, .principal = 4, .syscall = 5 };
    var s: Sample = .{};
    s.reset(key, 50);
    for (0..1000) |i| {
        var other = key;
        if (i % 2 == 0) other = .{ .pc = 6, .up = 7, .thread = 8, .principal = 9, .syscall = 10 };
        s.mergeContext(other);
        s.count += 1;
        try std.testing.expect(!s.due(50 + i, 1000));
    }
    try std.testing.expectEqual(@as(u64, 1000), s.count);
    inline for (.{ "pc", "up", "thread", "principal", "syscall" }) |field| {
        try std.testing.expectEqual(@as(@TypeOf(@field(s.key.?, field)), @intCast(mixed)), @field(s.key.?, field));
    }
    try std.testing.expect(s.due(1050, 1000));
    try std.testing.expect(!s.due(1050, 0));
    s.reset(key, std.math.maxInt(u64) - 499);
    try std.testing.expect(!s.due(499, 1000));
    try std.testing.expect(s.due(500, 1000));
    try std.testing.expectEqual(@as(u64, 0), s.count);
}
