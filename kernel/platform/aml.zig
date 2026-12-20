const std = @import("std");
const Bad = error.UnsupportedAml;

// PkgLengthは長さ欄自体を含み、直前の命令を含まない。入れ子を読む前に
// 部分列へ切り出し、次のオブジェクトから引数を借りないようにする。
pub const Reader = struct {
    rest: []const u8,

    fn take(self: *Reader, n: usize) ![]const u8 {
        if (self.rest.len < n) return Bad;
        const result = self.rest[0..n];
        self.rest = self.rest[n..];
        return result;
    }

    pub fn byte(self: *Reader) !u8 {
        return (try self.take(1))[0];
    }

    pub fn package(self: *Reader) !Reader {
        const first = try self.byte();
        const extra: usize = first >> 6;
        if (extra != 0 and first & 0x30 != 0) return Bad;
        var size: usize = if (extra == 0) first & 0x3f else first & 0xf;
        for (try self.take(extra), 0..) |b, i| size |= @as(usize, b) << @intCast(4 + 8 * i);
        if (size <= extra) return Bad;
        return .{ .rest = try self.take(size - extra - 1) };
    }

    pub fn integer(self: *Reader) !u64 {
        return switch (try self.byte()) {
            0 => 0,
            1 => 1,
            0xff => std.math.maxInt(u64),
            0x0a => try self.byte(),
            0x0b => std.mem.readInt(u16, (try self.take(2))[0..2], .little),
            0x0c => std.mem.readInt(u32, (try self.take(4))[0..4], .little),
            0x0e => std.mem.readInt(u64, (try self.take(8))[0..8], .little),
            else => Bad,
        };
    }

    fn name(self: *Reader) ![]const u8 {
        const id = try self.take(4);
        for (id, 0..) |ch, i| {
            if (ch != '_' and !std.ascii.isUpper(ch) and !(i != 0 and std.ascii.isDigit(ch))) return Bad;
        }
        return id;
    }

    // 実行せずに終端まで進める宣言だけを読む。BufferやMethodの中の名前を
    // 外側の名前空間の宣言として拾うと、無関係なGSIに割込みを向けてしまう。
    fn next(self: *Reader) !Member {
        var op: u16 = try self.byte();
        if (op == 0x5b) op = 0x5b00 | @as(u16, try self.byte());
        switch (op) {
            0x10, 0x14, 0x5b82 => {
                var body = try self.package();
                if (op == 0x10 and std.mem.startsWith(u8, body.rest, "\\")) _ = try body.byte();
                const id = try body.name();
                return .{ .id = id, .op = op, .body = body };
            },
            0x08 => {
                const id = try self.name();
                const value = self.rest;
                if (value.len == 0) return Bad;
                switch (value[0]) {
                    0x11, 0x12, 0x13 => {
                        _ = try self.byte();
                        _ = try self.package();
                    },
                    0x0d => _ = try self.take(1 + (std.mem.indexOfScalar(u8, value, 0) orelse return Bad)),
                    else => _ = try self.integer(),
                }
                return .{ .id = id, .op = op, .body = .{ .rest = value[0 .. value.len - self.rest.len] } };
            },
            0x5b80 => {
                _ = try self.name();
                _ = try self.byte();
                _ = try self.integer();
                _ = try self.integer();
            },
            0x5b81, 0x5b86, 0x5b87 => _ = try self.package(),
            0xa3 => {},
            else => return Bad,
        }
        return .{};
    }
};

const Member = struct {
    id: []const u8 = "",
    op: u16 = 0,
    body: Reader = .{ .rest = &.{} },

    fn is(self: Member, id: []const u8) bool {
        return std.mem.eql(u8, self.id, id);
    }

    fn constant(self: Member) !Reader {
        var r = self.body;
        if (self.op == 0x08) return r;
        // 引数なしで定数をそのまま返すメソッドだけはNameと同じ扱いにできる。
        if (self.op != 0x14 or try r.byte() & 7 != 0 or try r.byte() != 0xa4) return Bad;
        return r;
    }
};

// ACPI 6.4 §6.2.13。セグメント0・バス0のスロットとINTA〜INTDを添字にする。
pub const Routes = [32][4]u8;

fn entries(value: Reader) !Routes {
    var r = value;
    if (try r.byte() != 0x12) return Bad;
    var list = try r.package();
    if (r.rest.len != 0) return Bad;
    var routes: Routes = @splat(@splat(0));
    const count = try list.byte();
    for (0..count) |_| {
        if (try list.byte() != 0x12) return Bad;
        var item = try list.package();
        if (try item.byte() != 4) return Bad;
        const address = try item.integer();
        const pin = try item.integer();
        // Link Deviceの現在の設定は定数から判別できない。Sourceが0の直結だけを使う。
        if (address >> 16 >= 32 or address & 0xffff != 0xffff or pin > 3 or try item.integer() != 0) return Bad;
        const gsi = try item.integer();
        if (item.rest.len != 0 or gsi < 16 or gsi > 255 or routes[address >> 16][pin] != 0) return Bad;
        routes[address >> 16][pin] = @intCast(gsi);
    }
    if (list.rest.len != 0) return Bad;
    return routes;
}

fn rootBridge(device: Reader) !?Routes {
    var d = device;
    var pci = false;
    var root = true;
    var table: ?Member = null;
    var hid = false;
    var segment = false;
    var bus = false;
    while (d.rest.len != 0) {
        const m = try d.next();
        if (m.is("_PRT")) {
            if (table != null) return Bad;
            table = m;
        } else if (m.is("_HID")) {
            if (hid) return Bad;
            hid = true;
            var value = m.constant() catch continue;
            const id = value.integer() catch continue;
            // EISAID("PNP0A03") と EISAID("PNP0A08")。
            pci = value.rest.len == 0 and (id == 0x030ad041 or id == 0x080ad041);
        } else if (m.is("_SEG") or m.is("_BBN")) {
            const seen = if (m.is("_SEG")) &segment else &bus;
            if (seen.*) return Bad;
            seen.* = true;
            var value = try m.constant();
            if (try value.integer() != 0 or value.rest.len != 0) root = false;
        }
    }
    if (!pci or !root or table == null) return null;
    return try entries(try table.?.constant());
}

pub fn pciRoutes(bytes: []const u8) !?Routes {
    var root = Reader{ .rest = bytes };
    var found: ?Routes = null;
    while (root.rest.len != 0) {
        const scope = try root.next();
        if (scope.op != 0x10 or !scope.is("_SB_")) continue;
        var bus = scope.body;
        while (bus.rest.len != 0) {
            const device = try bus.next();
            if (device.op != 0x5b82) continue;
            if (try rootBridge(device.body)) |routes| {
                if (found != null) return Bad;
                found = routes;
            }
        }
    }
    return found;
}

// iASLで生成したScope(_SB) / Device(PCI0)の直結2経路。スコープだけが2バイト長。
const fixture = [_]u8{
    0x10, 0x44, 0x4,  0x5f, 0x53, 0x42, 0x5f, 0x5b, 0x82, 0x3c, 0x50, 0x43,
    0x49, 0x30, 0x8,  0x5f, 0x48, 0x49, 0x44, 0xc,  0x41, 0xd0, 0xa,  0x8,
    0x8,  0x5f, 0x42, 0x42, 0x4e, 0x0,  0x8,  0x5f, 0x53, 0x45, 0x47, 0x0,
    0x8,  0x5f, 0x50, 0x52, 0x54, 0x12, 0x1b, 0x2,  0x12, 0xb,  0x4,  0xc,
    0xff, 0xff, 0x5,  0x0,  0x0,  0x0,  0xa,  0x1b, 0x12, 0xc,  0x4,  0xc,
    0xff, 0xff, 0x6,  0x0,  0xa,  0x3,  0x0,  0xa,  0x78,
};

test "static root PCI routing accepts complete packages only" {
    const routes = (try pciRoutes(&fixture)).?;
    try std.testing.expectEqual(27, routes[5][0]);
    try std.testing.expectEqual(120, routes[6][3]);
    try std.testing.expectEqual(0, routes[5][1]);
    for (1..fixture.len) |i| try std.testing.expectError(Bad, pciRoutes(fixture[0..i]));
    var data = fixture;
    data[35] = 1;
    try std.testing.expect(try pciRoutes(&data) == null);
    // 同一Device内でのバス番号や種別の再定義は、最後の宣言で上書きしない。
    for ([_][]const u8{ "_BBN", "_HID" }) |name| {
        data = fixture;
        @memcpy(data[31..35], name);
        try std.testing.expectError(Bad, pciRoutes(&data));
    }
    data = fixture;
    data[53] = 1;
    try std.testing.expectError(Bad, pciRoutes(&data));
    data = fixture;
    data[62] = 5;
    data[65] = 0;
    try std.testing.expectError(Bad, pciRoutes(&data));
    try std.testing.expectError(Bad, pciRoutes(&(fixture ++ fixture)));
    // Bufferの中に同じバイト列が出現しても、宣言された経路に見せかけられない。
    const hidden = "\x08DATA\x11\x49\x04\x0a\x45".* ++ fixture;
    try std.testing.expect(try pciRoutes(&hidden) == null);
}
