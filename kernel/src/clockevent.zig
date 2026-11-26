const std = @import("std");
const lapic = @import("lapic.zig");
const clock = @import("realtime_clock.zig");
const scheduler = @import("scheduler_connection.zig");
const smp = @import("smp.zig");

// KernelState serializes publication; only the BSP programs this timer.
// Zero means no registered native timer waiter. FD/object generations and
// wait tokens are validated under KernelState, never trusted from an IRQ.
var waiter_deadline_ns: u64 = 0;
// T holders serialize writers; BSP IRQ/rearm reads only the scalar slot.
// Release/acquire orders each publication after the index transition, without
// lending node pointers or requiring T in the timer programmer.
var thread_deadline_ns: u64 = 0;
var thread_retry_ns: u64 = 0; // BSP only, IF=0; independent of K contention.
var test_thread_notifications: u64 = 0;
var contention_retry_ns: u64 = 0; // BSP only, with local IRQs disabled.
// BSP-only last successful physical arm, separate from the logical cache.
var physical_arm_ns: u64 = 0;
// An unconsumed tick remains due even after a notification crosses its boundary.
var pending_tick_ns: u64 = 0;
// BSP-only successful logical program, not proof that the IRQ was consumed.
// Wake IPIs may observe an expired countdown with its timer IRQ still pending.
var programmed_deadline_ns: u64 = 0;

// Host tests exercise publication without issuing privileged APIC operations.
// The notifier remains mandatory so a missing notification cannot pass silently.
var test_notifier: ?*const fn () void = null;
pub const TestState = struct { thread: u64, thread_retry: u64, thread_notifications: u64, deadline: u64, retry: u64, programmed: u64, physical: u64, tick: u64, notifier: ?*const fn () void };

pub fn testInstallNotifier(notifier: *const fn () void) TestState {
    if (!@import("builtin").is_test) @compileError("test-only clock notifier");
    const saved = TestState{ .thread = thread_deadline_ns, .thread_retry = thread_retry_ns, .thread_notifications = test_thread_notifications, .deadline = waiter_deadline_ns, .retry = contention_retry_ns, .programmed = programmed_deadline_ns, .physical = physical_arm_ns, .tick = pending_tick_ns, .notifier = test_notifier };
    thread_deadline_ns = 0;
    thread_retry_ns = 0;
    test_thread_notifications = 0;
    waiter_deadline_ns = 0;
    contention_retry_ns = 0;
    programmed_deadline_ns = 0;
    physical_arm_ns = 0;
    pending_tick_ns = 0;
    test_notifier = notifier;
    return saved;
}

pub fn testRestoreState(saved: TestState) void {
    if (!@import("builtin").is_test) @compileError("test-only clock state");
    thread_deadline_ns = saved.thread;
    thread_retry_ns = saved.thread_retry;
    test_thread_notifications = saved.thread_notifications;
    waiter_deadline_ns = saved.deadline;
    contention_retry_ns = saved.retry;
    programmed_deadline_ns = saved.programmed;
    physical_arm_ns = saved.physical;
    pending_tick_ns = saved.tick;
    test_notifier = saved.notifier;
}

const profile_log = @import("kernel_log.zig");
pub const delivery_profile_enabled = profile_log.ring_enabled;
pub const DeliveryOutcome = enum {
    fd_ineligible,
    fd_shootdown,
    fd_lock_busy,
    thread_more_due,
    thread_publish_failed,
};

const IrqCounts = struct {
    total: u64 = 0,
    maintenance: u64 = 0,
    waiter: u64 = 0,
    thread: u64 = 0,
    retry: u64 = 0,
    other: u64 = 0,
    delivery: [@typeInfo(DeliveryOutcome).@"enum".fields.len]u64 = @splat(0),
    next_log: u64 = 0,
    fn add(self: *@This(), now: u64, tick: bool, due: bool, retry: bool, thread_due: bool) bool {
        self.total +|= 1;
        if (tick) self.maintenance +|= 1 else if (retry) self.retry +|= 1 else if (thread_due) self.thread +|= 1 else if (due) self.waiter +|= 1 else self.other +|= 1;
        if (self.next_log == 0) {
            self.next_log = now +| 10_000_000_000;
            return false;
        }
        if (now < self.next_log or self.next_log == std.math.maxInt(u64)) return false;
        // No catch-up burst, including a time jump. Advance BEFORE try-append:
        // a dropped record must not format again at the next IRQ.
        self.next_log = now +| 10_000_000_000;
        return true;
    }
};
var irq_counts: if (delivery_profile_enabled) IrqCounts else void = if (delivery_profile_enabled) .{} else {};

pub fn recordDeliveryOutcome(outcome: DeliveryOutcome) void {
    if (comptime !delivery_profile_enabled) return;
    // The BSP timer handler is the sole writer with local interrupts masked.
    // A rejected delivery can occur on a regular maintenance IRQ as well.
    irq_counts.delivery[@intFromEnum(outcome)] +|= 1;
}
// BSP only, IF=0; no new lock, allocation, serial output or boot-buffer write.
// Maintenance subsumes coincident waiter IRQs. Retry and unclassified IRQs
// are reported separately, never hidden in a claim of a universal 1kHz cap.
fn retryConstrained(now: u64, waiter: u64, retry: u64, programmed: u64) bool {
    return waiter != 0 and retry != 0 and retry >= waiter and programmed == retry and now >= retry;
}
pub fn recordTimerInterrupt(now: ?u64, tick: bool) void {
    if (comptime !delivery_profile_enabled) return;
    const ns = now orelse return;
    const waiter = publishedWaiterDeadline();
    const thread = publishedThreadDeadline();
    if (irq_counts.add(ns, tick, waiter != 0 and waiter <= ns, retryConstrained(ns, waiter, contention_retry_ns, programmed_deadline_ns) or retryConstrained(ns, thread, thread_retry_ns, programmed_deadline_ns), thread != 0 and thread <= ns)) {
        profile_log.writeProfileFmt("lapic-irq: ns={} total={} maintenance={} waiter={} thread={} retry={} other={}\n", .{ ns, irq_counts.total, irq_counts.maintenance, irq_counts.waiter, irq_counts.thread, irq_counts.retry, irq_counts.other });
        // Keep each snapshot within the ring formatter's 256-byte limit even
        // with full-width counters. Join the two snapshots by their timestamp.
        profile_log.writeProfileFmt("lapic-delivery: ns={} fd_ineligible={} fd_shootdown={} fd_lock_busy={} thread_more_due={} thread_publish_failed={}\n", .{
            ns,
            irq_counts.delivery[@intFromEnum(DeliveryOutcome.fd_ineligible)],
            irq_counts.delivery[@intFromEnum(DeliveryOutcome.fd_shootdown)],
            irq_counts.delivery[@intFromEnum(DeliveryOutcome.fd_lock_busy)],
            irq_counts.delivery[@intFromEnum(DeliveryOutcome.thread_more_due)],
            irq_counts.delivery[@intFromEnum(DeliveryOutcome.thread_publish_failed)],
        });
    }
}

pub fn kernelStaticStorageEndAddr() usize {
    return @max(@intFromPtr(&physical_arm_ns) + @sizeOf(u64), @max(@intFromPtr(&pending_tick_ns) + @sizeOf(u64), storageEnd()));
}
fn storageEnd() usize {
    const diagnostic_end = if (delivery_profile_enabled) @intFromPtr(&irq_counts) + @sizeOf(IrqCounts) else 0;
    return @max(@intFromPtr(&thread_deadline_ns) + @sizeOf(u64), @max(@intFromPtr(&thread_retry_ns) + @sizeOf(u64), @max(diagnostic_end, @max(lapic.kernelStaticStorageEndAddr(), @max(@intFromPtr(&programmed_deadline_ns) + @sizeOf(u64), @max(@intFromPtr(&waiter_deadline_ns) + @sizeOf(u64), @intFromPtr(&contention_retry_ns) + @sizeOf(u64)))))));
}

/// The last published waiter deadline (0: none), for consistency checks.
pub fn publishedWaiterDeadline() u64 {
    return @atomicLoad(u64, &waiter_deadline_ns, .acquire);
}

pub fn publish(deadline: ?u64) bool {
    const next = deadline orelse 0;
    return @atomicRmw(u64, &waiter_deadline_ns, .Xchg, next, .release) != next;
}

// Called after dropping KernelState. A later publisher may already have
// replaced the deadline; rearm always loads the newest value, not an argument
// captured before unlocking. Duplicate maintenance IPIs are harmless.
pub fn notifyChanged() void {
    if (@import("builtin").is_test) {
        const notify = test_notifier orelse @panic("clockevent: missing host test notifier");
        notify();
        return;
    }
    if (scheduler.isBootstrapSchedulerCpu()) {
        contention_retry_ns = 0;
        rearm();
    } else if (!smp.interruptCpu(0)) {
        @panic("clockevent: cannot notify deadline owner CPU");
    }
}

pub fn publishedThreadDeadline() u64 {
    return @atomicLoad(u64, &thread_deadline_ns, .acquire);
}

pub fn deadlineBecameEarlier(previous: u64, next: u64) bool {
    return next != 0 and (previous == 0 or next < previous);
}

/// Only ThreadTableState.unlock publishes; T fixes writer order before release.
pub fn publishThread(deadline: u64) void {
    @atomicStore(u64, &thread_deadline_ns, deadline, .release);
}

// Caller has published under T, then dropped T while keeping IF=0. This
// function takes no K/T lock and waits for no handler acknowledgement, so an
// outer K/window lock is safe. xAPIC may wait for ICR idle, as existing wake
// IPIs do; the BSP maintenance handler only rearms, never acquires K or T.
// Keep this separate: a T notification must not clear K's contention retry.
pub fn notifyThreadEarlier() void {
    if (@import("builtin").is_test) {
        _ = @atomicRmw(u64, &test_thread_notifications, .Add, 1, .monotonic);
        return;
    }
    notifyThreadWith(ThreadTransport);
}

const ThreadTransport = struct {
    fn capable() bool {
        // Boot-published capabilities, never an AP's transient clock sample.
        return clock.monotonicSourceReady() and lapic.highResolutionReady();
    }
    fn isBsp() bool {
        return scheduler.isBootstrapSchedulerCpu();
    }
    fn arm() void {
        rearm();
    }
    fn interrupt() bool {
        return smp.interruptCpu(0);
    }
};
fn activateThreadWith(comptime Transport: type) void {
    if (Transport.capable()) Transport.arm();
}
fn notifyThreadWith(comptime Transport: type) void {
    if (!Transport.capable()) return;
    if (Transport.isBsp()) Transport.arm() else if (!Transport.interrupt())
        @panic("clockevent: cannot notify thread deadline owner CPU");
}

pub fn activateThreadDeadlines() void {
    // BSP boot, IF=0, after both existing capabilities are published. A
    // publisher observing disabled capability may omit its IPI: this acquire
    // re-read arms its latest slot. A later publisher observes enabled
    // capability and notifies, including if it races this re-read. No extra
    // readiness flag or AP clock sampling window is needed.
    activateThreadWith(ThreadTransport);
}

// BSP timer IRQ only, IF=0. Reuse the delivery snapshot so failed work is
// revisited without reading a clock per candidate or disturbing K retry.
// 50us is a retry target, not a minimum IRQ/visit interval: K/tick may win.
pub fn finishThreadDelivery(now_ns: u64, retry: bool) void {
    thread_retry_ns = if (retry) now_ns +| 50_000 else 0;
}

pub fn testThreadRetry() u64 {
    if (!@import("builtin").is_test) @compileError("test-only retry");
    return thread_retry_ns;
}

pub fn testThreadNotifications() u64 {
    if (!@import("builtin").is_test) @compileError("test-only notifications");
    return @atomicLoad(u64, &test_thread_notifications, .monotonic);
}

pub fn waiterIsDue(now_ns: u64) bool {
    const deadline = @atomicLoad(u64, &waiter_deadline_ns, .acquire);
    return deadline != 0 and deadline <= now_ns;
}

// An interrupt must not spin on the interrupted CPU's KernelState lock, nor
// storm at a one-count deadline before that CPU can resume and release it.
// This bounded retry applies to actual lock contention or unsafe interrupted
// copyout (TLB shootdown), not ordinary timer waits. A publisher can bring the
// deadline forward again on unlock.
pub fn deferContendedDelivery(now_ns: u64) void {
    contention_retry_ns = now_ns +| 50_000;
}

// Existing K-only callers model their own slot without observing T globals.
pub fn selectDeadline(now_ns: u64, waiter: u64, retry: u64) u64 {
    return selectDeadlines(now_ns, waiter, retry, 0, 0);
}

pub fn selectDeadlines(now_ns: u64, waiter: u64, retry: u64, thread: u64, thread_retry: u64) u64 {
    const next_tick = now_ns +| (1_000_000 - now_ns % 1_000_000);
    const k = if (waiter == 0) next_tick else @min(next_tick, @max(waiter, retry));
    return if (thread == 0) k else @min(k, @max(thread, thread_retry));
}

// IF is clear. No K/T or blocking acquisition; monotonicNs uses the clock
// publication try lock. The existing scheduler tick remains an absolute 1 ms boundary;
// inserting a sub-ms timer interrupt does not move that boundary or charge a
// second scheduler tick. Long deadlines are automatically revisited at ticks.
pub fn rearm() void {
    rearmForEvent(false);
}

pub fn rearmAfterTimerInterrupt() void {
    rearmForEvent(true);
}

fn rearmForEvent(timer_expired: bool) void {
    if (!scheduler.isBootstrapSchedulerCpu()) return;
    rearmWithClock(lapic, clock.monotonicNs(), timer_expired);
}

fn rearmWithClock(comptime Timer: type, now: ?u64, timer_expired: bool) void {
    if (now) |now_ns| {
        if (timer_expired or pending_tick_ns == 0)
            pending_tick_ns = now_ns +| (1_000_000 - now_ns % 1_000_000);
        const deadline = @min(pending_tick_ns, selectDeadlines(now_ns, @atomicLoad(u64, &waiter_deadline_ns, .acquire), contention_retry_ns, publishedThreadDeadline(), thread_retry_ns));
        // Leave a matching countdown (or its pending IRQ) untouched on wake.
        // A real timer IRQ must renew even an equal already-due deadline; the
        // cache never replaces remote publication or waiter token validation.
        if (!timer_expired and programmed_deadline_ns != 0 and programmed_deadline_ns == deadline) return;
        // Cache the logical value, not the clamped arm: repeated IPIs for an
        // expired 1ns sleep must not slide the same countdown into the future.
        const target = @max(deadline, now_ns +| 10_000);
        // Preserve even an expired arm whose IRQ is pending. If L <= P,
        // clamping must not postpone it. L > P legitimately permits delay:
        // L is the true min including the unconsumed tick, so nothing is due
        // before L. In particular a crossed tick cannot disappear via now.
        if (!timer_expired and physical_arm_ns != 0 and deadline <= physical_arm_ns and target >= physical_arm_ns) return;
        if (Timer.armDeadline(now_ns, target)) {
            physical_arm_ns = target;
            programmed_deadline_ns = deadline;
            return;
        }
    }
    // Failure/fallback does not prove the absolute countdown is installed.
    // Clear before retry so a later successful clock cannot skip its program.
    programmed_deadline_ns = 0;
    physical_arm_ns = 0;
    pending_tick_ns = 0;
    // Without an absolute clockevent, a wake/maintenance IPI must leave the
    // existing countdown alone. Reloading 1 ms at each RPC wake starves time.
    // Only the actual timer IRQ may reload, including when expiry is already
    // pending while a higher-priority IPI sees current_count == 0.
    if (fallbackShouldReload(timer_expired))
        _ = Timer.armTimer(Timer.timerInitialCount(@import("boot/main_static.zig").lapic_timer_initial_count));
}

const TestTimer = struct {
    var absolute_calls: usize = 0;
    var fallback_calls: usize = 0;
    var deadline: u64 = 0;
    var succeeds: bool = true;

    fn armDeadline(_: u64, wanted: u64) bool {
        absolute_calls += 1;
        deadline = wanted;
        return succeeds;
    }

    fn armTimer(_: u32) bool {
        fallback_calls += 1;
        return succeeds;
    }

    fn timerInitialCount(fallback: u32) u32 {
        return fallback;
    }

    fn reset() void {
        absolute_calls = 0;
        fallback_calls = 0;
        deadline = 0;
        succeeds = true;
    }
};

test "clockevent suppresses equal wake programs but renews actual expiry" {
    const saved = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    defer testRestoreState(saved);
    TestTimer.reset();
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(usize, 1), TestTimer.absolute_calls);
    try std.testing.expectEqual(@as(u64, 2_000_000), programmed_deadline_ns);
    rearmWithClock(TestTimer, 1_900_000, false);
    try std.testing.expectEqual(@as(usize, 1), TestTimer.absolute_calls);

    _ = publish(1_950_000);
    rearmWithClock(TestTimer, 1_900_000, false);
    try std.testing.expectEqual(@as(usize, 2), TestTimer.absolute_calls);
    // Maintenance must not reload a one-shot whose IRQ is still pending.
    rearmWithClock(TestTimer, 1_960_000, false);
    try std.testing.expectEqual(@as(usize, 2), TestTimer.absolute_calls);
    rearmWithClock(TestTimer, 1_970_000, true);
    try std.testing.expectEqual(@as(usize, 3), TestTimer.absolute_calls);
    try std.testing.expectEqual(@as(u64, 1_950_000), programmed_deadline_ns);
    rearmWithClock(TestTimer, 1_980_000, true);
    try std.testing.expectEqual(@as(usize, 4), TestTimer.absolute_calls);
}

test "clockevent cache tracks earlier later cancelled retry and tick deadlines" {
    const saved = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    defer testRestoreState(saved);
    TestTimer.reset();
    rearmWithClock(TestTimer, 1_100_000, false);
    _ = publish(1_250_000);
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(u64, 1_250_000), TestTimer.deadline);
    _ = publish(1_750_000);
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(u64, 1_750_000), TestTimer.deadline);
    _ = publish(null);
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(u64, 2_000_000), TestTimer.deadline);
    _ = publish(1_050_000);
    deferContendedDelivery(1_100_000);
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(u64, 1_150_000), TestTimer.deadline);
    deferContendedDelivery(1_110_000);
    rearmWithClock(TestTimer, 1_110_000, false);
    try std.testing.expectEqual(@as(u64, 1_160_000), TestTimer.deadline);
    _ = publish(null);
    // A notification cannot consume the old tick boundary. Only the IRQ
    // below permits advancing to the following millisecond.
    rearmWithClock(TestTimer, 2_000_000, false);
    try std.testing.expectEqual(@as(u64, 2_010_000), TestTimer.deadline);
    rearmWithClock(TestTimer, 2_000_000, true);
    try std.testing.expectEqual(@as(u64, 3_000_000), TestTimer.deadline);
    try std.testing.expectEqual(@as(usize, 8), TestTimer.absolute_calls);

    const nested = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    try std.testing.expectEqual(@as(u64, 0), programmed_deadline_ns);
    testRestoreState(nested);
    try std.testing.expectEqual(@as(u64, 3_000_000), programmed_deadline_ns);
}

test "clockevent invalidates unsuccessful or unavailable absolute programs" {
    const saved = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    defer testRestoreState(saved);
    TestTimer.reset();
    rearmWithClock(TestTimer, 1_100_000, false);
    rearmWithClock(TestTimer, null, false);
    try std.testing.expectEqual(@as(u64, 0), programmed_deadline_ns);
    try std.testing.expectEqual(@as(usize, 0), TestTimer.fallback_calls);
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(usize, 2), TestTimer.absolute_calls);
    TestTimer.succeeds = false;
    _ = publish(1_250_000);
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(u64, 0), programmed_deadline_ns);
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(usize, 4), TestTimer.absolute_calls);
    rearmWithClock(TestTimer, 1_100_000, true);
    try std.testing.expectEqual(@as(usize, 1), TestTimer.fallback_calls);
    try std.testing.expectEqual(@as(u64, 0), programmed_deadline_ns);
    TestTimer.succeeds = true;
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(u64, 1_250_000), programmed_deadline_ns);
    rearmWithClock(TestTimer, null, true);
    try std.testing.expectEqual(@as(usize, 2), TestTimer.fallback_calls);
    try std.testing.expectEqual(@as(u64, 0), programmed_deadline_ns);
}

fn fallbackShouldReload(timer_expired: bool) bool {
    return timer_expired;
}

test "fallback clockevent notifications cannot postpone the pending tick" {
    var countdown: u32 = 1000;
    for (0..999) |_| {
        if (fallbackShouldReload(false)) countdown = 1000;
        countdown -= 1;
    }
    try std.testing.expectEqual(@as(u32, 1), countdown);
    // Even an expired countdown may have an IRQ already pending: an IPI
    // must not manufacture a second reload before its handler runs.
    try std.testing.expect(!fallbackShouldReload(false));
    try std.testing.expect(fallbackShouldReload(true));
}

test "clockevent deadline selection preserves tick and cancellation" {
    try std.testing.expectEqual(@as(u64, 1_250_000), selectDeadlines(1_100_000, 1_250_000, 0, 0, 0));
    try std.testing.expectEqual(@as(u64, 2_000_000), selectDeadlines(1_100_000, 0, 0, 0, 0));
    try std.testing.expectEqual(@as(u64, 2_000_000), selectDeadlines(1_100_000, 5_000_000, 0, 0, 0));
    try std.testing.expectEqual(@as(u64, 1_150_000), selectDeadlines(1_100_000, 1_050_000, 1_150_000, 0, 0));
    try std.testing.expectEqual(@as(u64, 3_000_000), selectDeadlines(2_000_000, 0, 0, 0, 0));
}

test "IRQ accounting rate window classifies retries and never retries dropped records" {
    var c: IrqCounts = .{};
    try std.testing.expect(!c.add(1, true, false, false, false));
    for (1..10000) |i| try std.testing.expect(!c.add(i * 1_000_000 + 1, true, false, false, false));
    try std.testing.expect(c.add(10_000_000_001, true, false, false, false));
    try std.testing.expectEqual(@as(u64, 10001), c.total);
    // Treat the preceding append as dropped: still no new attempt until 10s.
    try std.testing.expect(!c.add(10_000_000_002, false, true, false, false));
    try std.testing.expect(!c.add(10_000_050_002, false, true, true, false));
    try std.testing.expect(c.add(100_000_000_000, false, false, false, false));
    try std.testing.expect(!c.add(100_000_000_001, true, false, false, false));
    try std.testing.expect(!c.add(100_000_000_002, false, false, false, true));
    try std.testing.expectEqual(@as(u64, 1), c.thread);
    try std.testing.expectEqual(c.total, c.maintenance + c.waiter + c.thread + c.retry + c.other);
}

test "IRQ retry attribution excludes stale retry and later waiter" {
    try std.testing.expect(retryConstrained(1_050_000, 1_000_000, 1_050_000, 1_050_000));
    try std.testing.expect(!retryConstrained(2_500_000, 2_500_000, 1_050_000, 2_500_000));
    try std.testing.expect(!retryConstrained(1_050_000, 0, 1_050_000, 1_050_000));
    try std.testing.expect(!retryConstrained(1_000_000, 1_000_000, 1_050_000, 1_050_000));
}

test "clockevent thread and K slots isolate retries and earlier notifications" {
    const saved = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    defer testRestoreState(saved);
    try std.testing.expectEqual(@as(u64, 1_200_000), selectDeadlines(1_100_000, 1_200_000, 0, 1_300_000, 0));
    try std.testing.expectEqual(@as(u64, 1_300_000), selectDeadlines(1_100_000, 1_200_000, 1_500_000, 1_300_000, 0));
    try std.testing.expectEqual(@as(u64, 1_200_000), selectDeadlines(1_100_000, 1_200_000, 0, 1_150_000, 1_500_000));
    var old: u64 = 0;
    for ([_]u64{ 400, 500, 300, 0, 0, 600 }) |next| {
        publishThread(next);
        if (deadlineBecameEarlier(old, next)) notifyThreadEarlier();
        try std.testing.expectEqual(next, publishedThreadDeadline());
        old = next;
    }
    try std.testing.expectEqual(@as(u64, 3), testThreadNotifications());
    contention_retry_ns = 1_190_000;
    notifyThreadEarlier();
    try std.testing.expectEqual(@as(u64, 1_190_000), contention_retry_ns);
    publishThread(1);
    finishThreadDelivery(1_100_000, true);
    TestTimer.reset();
    rearmWithClock(TestTimer, 1_100_000, true);
    try std.testing.expectEqual(@as(u64, 1_150_000), TestTimer.deadline);
    finishThreadDelivery(1_100_000, false);
    rearmWithClock(TestTimer, 1_100_000, true);
    try std.testing.expectEqual(@as(u64, 1_110_000), TestTimer.deadline);
}

test "clockevent 1ns sleeps have 10us floor and logical cache cannot slide" {
    const saved = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    defer testRestoreState(saved);
    TestTimer.reset();
    var now: u64 = 1_100_000;
    for (0..1000) |_| {
        publishThread(now + 1);
        rearmWithClock(TestTimer, now, true);
        try std.testing.expect(TestTimer.deadline >= now + 10_000);
        const armed = TestTimer.deadline;
        const calls = TestTimer.absolute_calls;
        // Same logical deadline, repeatedly notified while the IRQ is pending.
        rearmWithClock(TestTimer, now + 100, false);
        rearmWithClock(TestTimer, now + 200, false);
        try std.testing.expectEqual(calls, TestTimer.absolute_calls);
        try std.testing.expectEqual(armed, TestTimer.deadline);
        try std.testing.expectEqual(now + 1, programmed_deadline_ns);
        now = armed;
    }
    try std.testing.expectEqual(@as(usize, 1000), TestTimer.absolute_calls);
    // Notifications without a high resolution clock never reload a tick.
    rearmWithClock(TestTimer, null, false);
    try std.testing.expectEqual(@as(usize, 0), TestTimer.fallback_calls);
}

test "clockevent earlier notification survives later publisher before notification" {
    const saved = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    defer testRestoreState(saved);
    // CPU A publishes earlier under T and retains its notification obligation.
    const notify_a = deadlineBecameEarlier(0, 1_200_000);
    publishThread(1_200_000);
    // CPU B acquires T after A drops it, and postpones or cancels the wait.
    for ([_]u64{ 1_800_000, 0 }) |later| {
        publishThread(later);
        try std.testing.expect(!deadlineBecameEarlier(1_200_000, later));
        if (notify_a) notifyThreadEarlier();
        TestTimer.reset();
        rearmWithClock(TestTimer, 1_100_000, false);
        try std.testing.expectEqual(if (later == 0) @as(u64, 2_000_000) else later, TestTimer.deadline);
        programmed_deadline_ns = 0;
    }
    try std.testing.expectEqual(@as(u64, 2), testThreadNotifications());
    // Reverse notification order also reads the latest (earliest) publication.
    publishThread(1_150_000);
    notifyThreadEarlier();
    if (notify_a) notifyThreadEarlier();
    rearmWithClock(TestTimer, 1_100_000, false);
    try std.testing.expectEqual(@as(u64, 1_150_000), TestTimer.deadline);
}

test "clockevent F1 alternating past slots cannot slide physical arm or pending tick" {
    const saved = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    defer testRestoreState(saved);
    // Do not consume the IRQ: after P it can still be pending in the APIC.
    for (0..4) |mode| {
        programmed_deadline_ns = 0;
        physical_arm_ns = 0;
        pending_tick_ns = 0;
        waiter_deadline_ns = 0;
        thread_deadline_ns = 0;
        TestTimer.reset();
        if (mode == 0) waiter_deadline_ns = 3_000_000;
        if (mode == 1 or mode == 2) thread_deadline_ns = 3_000_000;
        rearmWithClock(TestTimer, 10_000_000, false);
        const first = physical_arm_ns;
        for (0..1000) |i| {
            const now = 10_000_000 + i * 5_000;
            const past = if (i % 2 == 0) @as(u64, 1_000_000) else 2_000_000;
            if (mode == 0 or mode == 2) thread_deadline_ns = past;
            if (mode == 1) waiter_deadline_ns = past;
            rearmWithClock(TestTimer, now, false);
            try std.testing.expect(physical_arm_ns <= first);
            if (mode == 0 or mode == 2) thread_deadline_ns = if (mode == 2) 3_000_000 else 0;
            if (mode == 1) waiter_deadline_ns = 0;
        }
        const calls = TestTimer.absolute_calls;
        rearmWithClock(TestTimer, 15_000_000, true);
        try std.testing.expectEqual(calls + 1, TestTimer.absolute_calls);
        try std.testing.expect(physical_arm_ns >= 15_010_000);
    }
}

test "clockevent F1 different past deadlines preserve pending arm and K cancellation may delay" {
    const saved = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    defer testRestoreState(saved);
    TestTimer.reset();
    waiter_deadline_ns = 1_200_000;
    rearmWithClock(TestTimer, 1_100_000, false);
    waiter_deadline_ns = 0;
    rearmWithClock(TestTimer, 1_110_000, false);
    try std.testing.expectEqual(@as(u64, 2_000_000), physical_arm_ns);
    for (0..1000) |i| {
        thread_deadline_ns = 1 + i;
        rearmWithClock(TestTimer, 1_990_000 + i * 5_000, false);
        try std.testing.expect(physical_arm_ns <= 2_000_000);
    }
}

const TestThreadTransport = struct {
    var clock_ready = false;
    var arm_ready = false;
    var bsp = false;
    var ipis: usize = 0;
    fn capable() bool {
        return clock_ready and arm_ready;
    }
    fn isBsp() bool {
        return bsp;
    }
    fn arm() void {
        rearmWithClock(TestTimer, 1_100_000, false);
    }
    fn interrupt() bool {
        ipis += 1;
        return true;
    }
};

test "clockevent F3 tick only AP sends no IPI and activation rereads published slot" {
    const saved = testInstallNotifier(struct {
        fn notify() void {}
    }.notify);
    defer testRestoreState(saved);
    TestTimer.reset();
    TestThreadTransport.bsp = false;
    TestThreadTransport.ipis = 0;
    for ([_][2]bool{ .{ false, false }, .{ false, true }, .{ true, false } }) |ready| {
        TestThreadTransport.clock_ready = ready[0];
        TestThreadTransport.arm_ready = ready[1];
        publishThread(1_200_000);
        notifyThreadWith(TestThreadTransport);
    }
    try std.testing.expectEqual(@as(usize, 0), TestThreadTransport.ipis);
    TestThreadTransport.clock_ready = true;
    TestThreadTransport.arm_ready = true;
    // No AP sample: null on that CPU cannot suppress the transport.
    notifyThreadWith(TestThreadTransport);
    try std.testing.expectEqual(@as(usize, 1), TestThreadTransport.ipis);
    TestThreadTransport.bsp = true;
    activateThreadWith(TestThreadTransport);
    try std.testing.expectEqual(@as(u64, 1_200_000), physical_arm_ns);
}
