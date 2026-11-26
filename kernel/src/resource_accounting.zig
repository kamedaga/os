//! Native elapsed execution service, independent of scheduler weights/policy.
//! The process-generation owner outlives every borrowing runqueue node. Only
//! committed ownership intervals are added; snapshots add pending time locally.
const std = @import("std");

pub const Process = struct {
    started_ns: ?u64 = null,
    total_ns: std.atomic.Value(u64) = .init(0),
    borrowers: std.atomic.Value(usize) = .init(0),

    pub fn retain(self: *Process) void {
        const old = self.borrowers.fetchAdd(1, .monotonic);
        if (old == std.math.maxInt(usize)) @panic("CPU accounting borrow overflow");
    }
    pub fn release(self: *Process) void {
        if (self.borrowers.fetchSub(1, .release) == 0) @panic("CPU accounting borrow underflow");
    }
    pub fn assertUnborrowed(self: *const Process) void {
        if (self.borrowers.load(.acquire) != 0) @panic("process accounting reclaimed with live scheduler borrower");
    }
    pub fn charge(self: *Process, ns: u64) void {
        var old = self.total_ns.load(.monotonic);
        while (self.total_ns.cmpxchgWeak(old, old +| ns, .release, .monotonic)) |changed| old = changed;
    }
    pub fn read(self: *const Process) u64 {
        return self.total_ns.load(.acquire);
    }
};

test "process CPU service retains exited threads and saturates without wrap" {
    var process: Process = .{};
    process.retain();
    process.retain();
    process.charge(40);
    process.release();
    process.charge(60);
    try std.testing.expectEqual(@as(u64, 100), process.read());
    try std.testing.expectEqual(@as(usize, 1), process.borrowers.load(.acquire));
    process.release();
    process.assertUnborrowed();
    process.charge(std.math.maxInt(u64));
    process.charge(100);
    try std.testing.expectEqual(std.math.maxInt(u64), process.read());
}
