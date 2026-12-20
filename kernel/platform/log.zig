const std = @import("std");
const serial = @import("serial");

extern fn log_milliseconds() u64;
extern fn kernel_record(data: [*]const u8, size: usize) void;

// 秒は最小5桁。長時間稼働しても折り返さず、u64のミリ秒値は最大24字に収まる。
fn timestamp(buffer: *[24]u8, ms: u64) []const u8 {
    return std.fmt.bufPrint(buffer, "[{d:0>5}.{d:0>3}] ", .{ ms / 1000, ms % 1000 }) catch unreachable;
}

// panicでは原因を先に送り、追加のレジスタを読み出せなくても先頭を残す。
pub fn prefix() void {
    var buffer: [24]u8 = undefined;
    serial.write(timestamp(&buffer, log_milliseconds()));
}

pub const Output = enum { banner, boot, diagnostic };

pub fn write(comptime output: Output, comptime format: []const u8, args: anytype) void {
    var buffer: [192]u8 = undefined;
    const stamp = timestamp(buffer[0..24], log_milliseconds());
    const body = std.fmt.bufPrint(buffer[stamp.len..], format ++ "\n", args) catch {
        serial.write(stamp);
        serial.write("Log line too long\n");
        return;
    };
    const line = buffer[0 .. stamp.len + body.len];
    // 初期Taskを実行するまではBSPだけがリングに書く。物理番地や例外情報を
    // 含む診断はシリアルに限定し、起動後のFD書込みの送信位置にも触れない。
    if (output != .diagnostic) kernel_record(line.ptr, line.len);
    if (output == .banner) {
        serial.write(stamp);
        serial.write("\x1b[1;32m");
        serial.write(body[0 .. body.len - 1]);
        serial.write("\x1b[0m\n");
    } else {
        serial.write(line);
    }
}

test "log timestamps preserve milliseconds and never wrap at five digits" {
    var buffer: [24]u8 = undefined;
    try std.testing.expectEqualStrings("[00000.000] ", timestamp(&buffer, 0));
    try std.testing.expectEqualStrings("[00000.009] ", timestamp(&buffer, 9));
    try std.testing.expectEqualStrings("[00000.999] ", timestamp(&buffer, 999));
    try std.testing.expectEqualStrings("[00001.000] ", timestamp(&buffer, 1000));
    try std.testing.expectEqualStrings("[100000.001] ", timestamp(&buffer, 100000001));
    try std.testing.expectEqualStrings("[18446744073709551.615] ", timestamp(&buffer, std.math.maxInt(u64)));
}
