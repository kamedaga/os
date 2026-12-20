const serial = @import("serial");
const log = @import("log.zig");

pub const Stage = enum(u8) { Boot, MemoryReady, CoreReady, Online };
var stage: Stage = .Boot;
var failed: u8 = 0;

// APはBSPの初期化中にも停止し得る。段階名だけを独立して読み書きする。
pub fn setStage(value: Stage) void {
    @atomicStore(Stage, &stage, value, .monotonic);
}

pub fn halt() noreturn {
    while (true) asm volatile ("cli; hlt");
}

// 二次障害で先頭の原因を上書きしない。通常ログのロックやヒープには依存しない。
pub fn begin(reason: []const u8) void {
    asm volatile ("cli");
    if (@atomicRmw(u8, &failed, .Xchg, 1, .seq_cst) != 0) halt();
    serial.write("\n");
    log.prefix();
    serial.write("PANIC stage=");
    serial.write(@tagName(@atomicLoad(Stage, &stage, .monotonic)));
    serial.write(" reason=");
    serial.write(reason);
}

pub fn detail(comptime name: []const u8, value: u64) void {
    serial.write("\n");
    log.prefix();
    serial.write("  " ++ name ++ "=");
    serial.writeHexRaw(value);
}

pub fn finish() noreturn {
    serial.write("\n");
    log.prefix();
    serial.write("HALTED\n");
    halt();
}

pub fn stop(reason: []const u8) noreturn {
    begin(reason);
    finish();
}

pub fn zigPanic(reason: []const u8, address: ?usize) noreturn {
    begin(reason);
    detail("return", address orelse @returnAddress());
    finish();
}
