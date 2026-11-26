const builtin = @import("builtin");
const log = @import("../kernel_log.zig");
const clock = @import("../realtime_clock.zig");

pub const enabled = log.ring_enabled and !builtin.is_test;

const sampling = @import("all_as_sample.zig");
const scheduler = @import("../scheduler_connection.zig");
const smp = @import("../smp.zig");
const unknown = @import("std").math.maxInt(u64);
const Cpu = struct {
    busy: u8 = 0,
    serial: u64 = 0,
    active_serial: u64 = 0,
    thread: usize = 0,
    nr: u64 = unknown,
    sample: sampling.Sample = .{},
};
var cpus: []Cpu = &.{};

pub fn initCpuStorage(count: usize) !void {
    if (comptime !enabled) return;
    cpus = try @import("../arch/x86_64/cpu_runtime.zig").alloc(Cpu, count);
    @memset(cpus, .{});
}

pub fn kernelStaticStorageEndAddr() usize {
    return @intFromPtr(&cpus) + @sizeOf(@TypeOf(cpus));
}

pub const SyscallToken = struct { cpu: usize, serial: u64 };

// CPU-local context is best effort: a migration or direct handoff may make
// the number unavailable. Match the observed thread and never guess from a
// saved user frame whose RAX may already contain a result. A try-only gate
// drops diagnostics on interrupt reentry without changing the IRQ window.
pub fn enterSyscall(nr: u64) ?SyscallToken {
    if (comptime !enabled) return null;
    const cpu = smp.currentCpuSlot();
    if (cpu >= cpus.len) return null;
    const slot = &cpus[cpu];
    if (@cmpxchgStrong(u8, &slot.busy, 0, 1, .acquire, .monotonic) != null) return null;
    defer @atomicStore(u8, &slot.busy, 0, .release);
    slot.serial +%= 1;
    if (slot.serial == 0) slot.serial = 1;
    slot.thread = scheduler.currentThread();
    slot.nr = nr;
    @atomicStore(u64, &slot.active_serial, slot.serial, .release);
    return .{ .cpu = cpu, .serial = slot.serial };
}

pub fn leaveSyscall(token: ?SyscallToken) void {
    if (comptime !enabled) return;
    const t = token orelse return;
    const slot = &cpus[t.cpu];
    // Clear even if an interrupt is sampling this CPU: a dropped exit must
    // not leave a number attributed to a later fault/lifecycle operation.
    _ = @cmpxchgStrong(u64, &slot.active_serial, t.serial, 0, .acq_rel, .acquire);
}

fn emitSample(cpu: usize, sample: sampling.Sample, now: u64, hz: u64, comptime kind: []const u8) void {
    const key = sample.key orelse return;
    const duration: u64 = if (hz == 0) 0 else @intCast(@as(u128, now -% sample.start) * 1000 / hz);
    log.writeProfileFmt("freeze-all-as: cpu={} thread={} principal=0x{x} syscall=0x{x} pc=0x{x} up=0x{x} kind={s} count={} duration_ms={} ticks={}\n", .{
        cpu, key.thread, key.principal, key.syscall, key.pc, key.up, kind, sample.count, duration, now -% sample.start,
    });
}

/// Count entries in one CPU-local second, independent of caller switches.
/// Mixed caller/context fields are marked rather than flushing short windows:
/// otherwise caller alternation can evict the evidence preceding a freeze.
/// No timer is installed; a final partial window may remain unreported.
pub fn beginAllAs(pc: usize, up: usize) void {
    if (comptime !enabled) return;
    const cpu = smp.currentCpuSlot();
    if (cpu >= cpus.len) return;
    const slot = &cpus[cpu];
    if (@cmpxchgStrong(u8, &slot.busy, 0, 1, .acquire, .monotonic) != null) return;
    defer @atomicStore(u8, &slot.busy, 0, .release);
    const thread = scheduler.currentThread();
    const key = sampling.Key{
        .pc = pc,
        .up = up,
        .thread = thread,
        .principal = @intFromEnum(scheduler.currentPrincipal()),
        .syscall = if (@atomicLoad(u64, &slot.active_serial, .acquire) != 0 and slot.thread == thread) slot.nr else unknown,
    };
    const now = clock.readCounter();
    const hz = clock.bootstrapCounterFrequencyHz();
    if (slot.sample.key == null) slot.sample.reset(key, now);
    if (slot.sample.due(now, hz)) {
        emitSample(cpu, slot.sample, now, hz, "window");
        slot.sample.reset(key, now);
    }
    slot.sample.mergeContext(key);
    slot.sample.count +|= 1;
}

/// Keep freeze diagnostics off serial and the service IPC queue: either can
/// obscure the wait being measured. The existing ring append never waits.
/// TSC time advances even while timer IRQs or userland readers cannot run.
/// Use the calibrated raw-TSC frequency, not KVM's 1 GHz pvclock units.
pub fn note(comptime step: []const u8, a: u64, b: u64, c: u64) void {
    if (comptime !enabled) return;
    const hz = clock.bootstrapCounterFrequencyHz();
    const ticks = clock.readCounter();
    const ms: u64 = if (hz == 0) 0 else @intCast(@as(u128, ticks) * 1000 / hz);
    log.writeProfileFmt("freeze-diag: ms={} cpu={} thread={} step={s} a=0x{x} b=0x{x} c=0x{x}\n", .{
        ms, @import("../smp.zig").currentCpuSlot(), @import("../scheduler_connection.zig").currentThread(), step, a, b, c,
    });
}

/// Stack-local observation only; never changes the wait's completion, retry
/// or interrupt conditions. Sample every 4096 spins, emit at most once per
/// 250 ms per waiter, and keep the rate limit even if the ring drops it.
pub const Wait = struct {
    polls: u32 = 0,
    last: ?u64 = null,

    pub fn poll(self: *Wait, comptime step: []const u8, a: u64, b: u64, c: u64) void {
        if (comptime !enabled) return;
        self.polls +%= 1;
        if (self.polls & 0xfff != 0) return;
        const now = clock.readCounter();
        const hz = clock.bootstrapCounterFrequencyHz();
        if (self.last) |last| {
            if (hz == 0 or @as(u128, now -% last) * 4 < hz) return;
            self.last = now;
            note(step, a, b, c);
        } else self.last = now;
    }
};
