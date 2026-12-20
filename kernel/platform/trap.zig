const serial = @import("serial");
const log = @import("log.zig");
const failure = @import("panic.zig");
const cpu = @import("x86_64/cpu.zig");
const probe = @import("boot_options").probe;

const Frame = extern struct {
    saved: [15]u64,
    vector: u64,
    code: u64,
    rip: u64,
    cs: u64,
    flags: u64,
    rsp: u64,
    ss: u64,
};

extern fn kernel_irq(vector: u64) bool;
extern fn probe_fault(u64, u64, u64) bool;

fn field(comptime name: []const u8, value: u64) void {
    serial.write(" " ++ name ++ "=");
    serial.writeHexRaw(value);
}

export fn trap_dispatch(frame: *const Frame, cr2: u64) callconv(.c) void {
    if (frame.vector >= 32 and kernel_irq(frame.vector)) return;
    if (probe and frame.vector == 3 and cpu.onDebugStack(@intFromPtr(frame))) {
        log.write(.diagnostic, "Breakpoint on IST4", .{});
        return;
    }
    // 起動試験で明示した命令だけを再実行する。任意のカーネル障害を
    // 利用者のページ欠落とみなすと、誤った番地にページを供給してしまう。
    if (probe and frame.vector == 14 and probe_fault(frame.rip, frame.code, cr2)) return;

    failure.begin(switch (frame.vector) {
        0 => "divide error",
        2 => "NMI",
        3 => "breakpoint",
        6 => "invalid opcode",
        8 => "double fault",
        13 => "general protection",
        14 => "page fault",
        18 => "machine check",
        else => "unexpected vector",
    });
    failure.detail("vector", frame.vector);
    field("error", frame.code);
    failure.detail("rip", frame.rip);
    field("rsp", frame.rsp);
    failure.detail("cs", frame.cs);
    field("rflags", frame.flags);
    failure.detail("cr3", cpu.currentRoot());
    if (frame.vector == 14) {
        failure.detail("cr2", cr2);
        serial.write(if (frame.code & 1 != 0) " protection" else " not-present");
        if (frame.code & 16 != 0)
            serial.write(" execute")
        else
            serial.write(if (frame.code & 2 != 0) " write" else " read");
        if (frame.code & 8 != 0) serial.write(" reserved-bit");
    }
    failure.finish();
}

export fn user_fault(id: u64, vector: u64, code: u64, ip: u64, address: u64) void {
    log.write(.diagnostic, "User fault thread={d} vector=0x{x} error=0x{x}", .{ id, vector, code });
    if (vector == 14)
        log.write(.diagnostic, "  rip=0x{x:0>16} cr2=0x{x:0>16}", .{ ip, address })
    else
        log.write(.diagnostic, "  rip=0x{x:0>16}", .{ip});
}
