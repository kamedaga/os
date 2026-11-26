//! The boot-only plan exclusion ends before state or AP user dispatch is
//! published. This is not a runtime substitute for the address-space lock.
pub fn permits(cpu: ?usize, state_ready: bool, user_dispatch: bool) bool {
    return cpu == 0 and !state_ready and !user_dispatch;
}

pub fn testBoundary() !void {
    const testing = @import("std").testing;
    try testing.expect(permits(0, false, false));
    for ([_]?usize{ null, 1, 71 }) |cpu| try testing.expect(!permits(cpu, false, false));
    try testing.expect(!permits(0, true, false));
    try testing.expect(!permits(0, false, true));
    try testing.expect(!permits(0, true, true));
}
