const std = @import("std");
const Plan = struct {
    pm1a: u16 = 0,
    pm1b: u16 = 0,
    smi_cmd: u16 = 0,
    acpi_enable: u8 = 0,
    s5a: u16 = 0,
    s5b: u16 = 0,
    reset_port: u16 = 0,
    reset_value: u8 = 0,
};
var plan: Plan = .{};
fn read32(b: []const u8, offset: usize) u32 {
    return std.mem.readInt(u32, b[offset..][0..4], .little);
}
fn read64(b: []const u8, offset: usize) u64 {
    return std.mem.readInt(u64, b[offset..][0..8], .little);
}

fn gasIoPort(b: []const u8, offset: usize, width: u8) ?u16 {
    if (b.len < offset + 12 or b[offset] != 1 or b[offset + 2] != 0 or
        b[offset + 1] != width or (b[offset + 3] != 0 and b[offset + 3] != width / 8)) return null;
    const address = read64(b, offset + 4);
    if (address == 0 or address > 0xffff) return null;
    return @intCast(address);
}

pub const ModeRegisters = struct {
    control: [2]u16,
    command: u16,
    enable: u8,
};

pub fn modeRegisters(fadt: []const u8) ?ModeRegisters {
    if (fadt.len < 116 or read32(fadt, 112) & (1 << 20) != 0 or fadt[89] != 2) return null;
    var result: ModeRegisters = .{ .control = .{ 0, 0 }, .command = 0, .enable = 0 };
    for (0..2) |bank| {
        const gas = 172 + bank * 12;
        var address: u64 = read32(fadt, 64 + bank * 4);
        if (fadt.len >= gas + 12 and read64(fadt, gas + 4) != 0)
            address = gasIoPort(fadt, gas, 16) orelse return null;
        if (address >= 0xffff or address % 2 != 0) return null;
        result.control[bank] = @intCast(address);
    }
    if (result.control[0] == 0 or result.control[0] == result.control[1]) return null;
    const command = read32(fadt, 48);
    const enable = fadt[52];
    if (command == 0 or command > 0xffff or enable == 0) return result;
    for (result.control) |port|
        if (port != 0 and command >= port and command - port <= 1) return result;
    for ([_]usize{ 53, 54, 55, 95 }) |index| if (enable == fadt[index]) return result;
    if (fadt.len >= 129 and fadt[116] == 1 and read64(fadt, 120) == command and fadt[128] == enable)
        return result;
    result.command = @intCast(command);
    result.enable = enable;
    return result;
}
fn s5Types(aml: []const u8) ?[2]u16 {
    var result: ?[2]u16 = null;
    var i: usize = 0;
    while (i + 8 < aml.len) : (i += 1) {
        if (aml[i] != 0x08) continue;
        var cursor = i + 1;
        if (aml[cursor] == '\\') cursor += 1;
        if (cursor + 5 >= aml.len or !std.mem.eql(u8, aml[cursor..][0..4], "_S5_") or aml[cursor + 4] != 0x12) continue;
        cursor += 5;
        var rest = @import("aml.zig").Reader{ .rest = aml[cursor..] };
        var package = rest.package() catch continue;
        if ((package.byte() catch continue) < 2) continue;
        const a = package.integer() catch continue;
        const b = package.integer() catch continue;
        if (a > 7 or b > 7) continue;
        const candidate: [2]u16 = .{ @intCast(a), @intCast(b) };
        // 名前空間を解釈せず定数だけを扱うため、候補が複数なら選ばない。
        if (result != null) return null;
        result = candidate;
    }
    return result;
}

pub fn prepare(fadt: []const u8, dsdt: []const u8) void {
    plan = .{};
    if (fadt.len < 116) return;
    if (fadt.len >= 129 and read32(fadt, 112) & (1 << 10) != 0) {
        plan.reset_port = gasIoPort(fadt, 116, 8) orelse 0;
        plan.reset_value = fadt[128];
    }
    const mode = modeRegisters(fadt) orelse return;
    const types = s5Types(dsdt) orelse return;
    plan.pm1a = mode.control[0];
    plan.pm1b = mode.control[1];
    plan.smi_cmd = mode.command;
    plan.acpi_enable = mode.enable;
    plan.s5a = types[0];
    plan.s5b = types[1];
}
fn inw(port: u16) u16 {
    return asm volatile ("inw %[port], %[value]"
        : [value] "={ax}" (-> u16),
        : [port] "{dx}" (port),
    );
}
fn outw(port: u16, value: u16) void {
    asm volatile ("outw %[value], %[port]"
        :
        : [value] "{ax}" (value),
          [port] "{dx}" (port),
    );
}
fn outb(port: u16, value: u8) void {
    asm volatile ("outb %[value], %[port]"
        :
        : [value] "{al}" (value),
          [port] "{dx}" (port),
    );
}

pub fn execute(action: c_uint) c_int {
    switch (action) {
        else => return -1,
        1 => {
            if (plan.reset_port == 0) return -12;
            outb(plan.reset_port, plan.reset_value);
        },
        0 => {
            if (plan.pm1a == 0) return -12;
            var value = inw(plan.pm1a);
            if (value & 1 == 0) {
                if (plan.smi_cmd == 0 or plan.acpi_enable == 0) return -12;
                outb(plan.smi_cmd, plan.acpi_enable);
                var attempts: usize = 0;
                while (attempts < 1_000_000 and inw(plan.pm1a) & 1 == 0) : (attempts += 1) asm volatile ("pause");
                value = inw(plan.pm1a);
                if (value & 1 == 0) return -12;
            }
            outw(plan.pm1a, (value & ~@as(u16, 0x3c00)) | ((plan.s5a & 7) << 10) | 0x2000);
            if (plan.pm1b != 0) {
                const b = inw(plan.pm1b);
                outw(plan.pm1b, (b & ~@as(u16, 0x3c00)) | ((plan.s5b & 7) << 10) | 0x2000);
            }
        },
    }
    // 書込み後すぐにCPUが止まるとは限らない。応答の猶予を設け、無応答でも
    // 編集権を持ったまま永久に待たない。
    for (0..100000) |_| asm volatile ("pause");
    return -12;
}

test "S5 AML package accepts byte constants and rejects ambiguity" {
    const aml = [_]u8{ 0x08, '\\', '_', 'S', '5', '_', 0x12, 0x07, 0x04, 0x0a, 5, 0x0a, 5, 0, 0 };
    try std.testing.expectEqual([2]u16{ 5, 5 }, s5Types(&aml).?);
    const ambiguous = aml ++ aml;
    try std.testing.expect(s5Types(&ambiguous) == null);
}
