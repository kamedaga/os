const scheduler = @import("scheduler_connection.zig");
const guards = @import("scheduler_test_trap_guards.zig");
comptime {
    _ = guards;
}

test "deadline K2a nanosleep exact duration zero invalid and expiry boundary" {
    try scheduler.testK2aNanosleep();
}
test "deadline K2a saturation indexed phase expiry and past deadline normal park" {
    try scheduler.testK2aExpiry();
}
test "deadline K2a syscall sentinel meanings stay at their boundaries" {
    try scheduler.testK2aSentinels();
}

test "deadline K2a PI frontend past deadline and absolute ns park" {
    try @import("futex_pi_runtime_test.zig").deadlines(@import("syscall/runtime.zig").PiFrontendTestSupport);
}

test "deadline K2a unlock publication transitions reconcile and claim" {
    try scheduler.testK2aPublication();
}
test "deadline K2a sub-ms expiry preserves tick slice accounting and kernel return" {
    try scheduler.testK2aSubMs();
}
test "deadline K2a IRQ blocking T admits K AS and rejects reverse ranks" {
    try scheduler.testK2aInterruptLocks();
}
