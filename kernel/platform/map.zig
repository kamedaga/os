const std = @import("std");

pub const page = 4096;
pub const direct = 0xffff800000000000;
pub const stacks = 0xffffffff40000000;
pub const image = 0xffffffff80000000;
pub const Entry = extern struct { base: u64, length: u64, kind: u64 };
pub const Range = struct {
    start: u64,
    end: u64,

    pub fn size(self: Range) u64 {
        return self.end - self.start;
    }

    pub fn intersects(a: Range, b: Range) bool {
        return a.start < b.end and b.start < a.end;
    }
};

// 低位1MiBはファームウェア領域として残す。断片の端を
// 外へ丸めると隣の予約領域を含むため、完全に含まれるページだけを返す。
pub fn usable(e: Entry) ?Range {
    if (e.kind != 0) return null;
    const end = std.mem.alignBackward(u64, e.base + e.length, page);
    const base = @max(e.base, 0x100000);
    if (base >= end) return null;
    const start = std.mem.alignForward(u64, base, page);
    return if (start < end) .{ .start = start, .end = end } else null;
}

pub fn select(entries: []const Entry, kernel: Range, limit: u64) !Range {
    if (kernel.end <= kernel.start or kernel.end > limit) return error.InvalidImage;
    var previous: u64 = 0;
    var best = Range{ .start = 0, .end = 0 };
    var covered = false;
    for (entries) |entry| {
        if (entry.length == 0 or entry.base < previous) return error.InvalidMap;
        previous = std.math.add(u64, entry.base, entry.length) catch return error.InvalidMap;
        if (entry.kind == 6 and entry.base <= kernel.start and previous >= kernel.end)
            covered = true;
        const r = usable(entry) orelse continue;
        // 直結写像がCPU別スタックのガードまで埋めてしまう配置を拒否する。
        if (r.end > @min(limit, stacks - direct) or r.intersects(kernel))
            return error.InvalidRam;
        if (r.size() > best.size()) best = r;
    }
    if (!covered) return error.ImageMissing;
    if (best.size() < 2 * 1024 * 1024) return error.InsufficientRam;
    return best;
}

test "exclude reserved and partial pages, reject overlaps and wraparound" {
    const kernel = Range{ .start = 0x200000, .end = 0x220000 };
    var entries = [_]Entry{
        .{ .base = 0, .length = 0x200000, .kind = 0 },
        .{ .base = 0x200000, .length = 0x20000, .kind = 6 },
        .{ .base = 0x220000, .length = 0x800000, .kind = 5 },
        .{ .base = 0xa20001, .length = 0x400002, .kind = 0 },
    };
    const limit = 1 << 36;
    const result = try select(&entries, kernel, limit);
    try std.testing.expectEqual(0xa21000, result.start);
    try std.testing.expectEqual(0xe20000, result.end);
    try std.testing.expectError(error.InvalidRam, select(&entries, kernel, 0xb00000));
    try std.testing.expectError(error.InsufficientRam, select(entries[0..3], kernel, limit));
    const high = Entry{ .base = stacks - direct - page, .length = 2 * page, .kind = 0 };
    try std.testing.expectError(error.InvalidRam, select(&.{ entries[1], high }, kernel, 1 << 52));
    entries[1].kind = 0;
    try std.testing.expectError(error.InvalidRam, select(&entries, kernel, limit));
    entries[1].kind = 1;
    try std.testing.expectError(error.ImageMissing, select(&entries, kernel, limit));
    entries[3].base = 0x400000;
    try std.testing.expectError(error.InvalidMap, select(&entries, kernel, limit));
    entries[3].base = std.math.maxInt(u64) - 4096;
    try std.testing.expectError(error.InvalidMap, select(&entries, kernel, limit));
}

// selectが全エントリの順序と終端の加算を検査した後に呼ぶ。
pub fn modulePages(entries: []const Entry, kernel: Range, data: Range, limit: u64) !Range {
    if (data.start < 0x100000 or data.start % page != 0 or data.end <= data.start or
        data.end > std.math.maxInt(u64) - (page - 1)) return error.InvalidBootModule;
    const pages = Range{ .start = data.start, .end = std.mem.alignForward(u64, data.end, page) };
    if (pages.end > limit or pages.intersects(kernel)) return error.InvalidBootModule;
    for (entries) |e| {
        if (e.kind == 6 and e.base <= pages.start and pages.end <= e.base + e.length) return pages;
    }
    return error.InvalidBootModule;
}

test "module pages exclude kernel, reserved RAM and partial pages" {
    const kernel_area = Range{ .start = 0x100000, .end = 0x180000 };
    const entries = [_]Entry{.{ .base = 0x100000, .length = 0x100000, .kind = 6 }};
    const ok = try modulePages(&entries, kernel_area, .{ .start = 0x180000, .end = 0x180001 }, 0x200000);
    try std.testing.expectEqual(@as(u64, 0x181000), ok.end);
    for ([_]Range{
        kernel_area,
        .{ .start = 0x180001, .end = 0x181000 },
        .{ .start = 0x1ff000, .end = 0x200001 },
        .{ .start = 0x1ff000, .end = std.math.maxInt(u64) },
    }) |invalid| try std.testing.expectError(error.InvalidBootModule, modulePages(&entries, kernel_area, invalid, 0x300000));
}
