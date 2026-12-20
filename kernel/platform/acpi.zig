const std = @import("std");
const map = @import("map.zig");
const aml = @import("aml.zig");

// xAPICの物理宛先0xffはブロードキャスト用。CPU番号はAPIC IDと別に割り当てる。
pub const max_cpus = 255;
pub const Controller = struct { address: u32, first: u32, id: u8 };
pub const Route = struct { gsi: u32, low: bool, level: bool };
pub const Window = extern struct {
    base: u64,
    segment: u16,
    first: u8,
    last: u8,

    // MCFGの基準は開始バスではなく、セグメントのバス0。
    pub fn range(self: Window) map.Range {
        return .{
            .start = self.base + (@as(u64, self.first) << 20),
            .end = self.base + ((@as(u64, self.last) + 1) << 20),
        };
    }
};
const remapping = @import("remapper.zig");
pub const Remapper = remapping.Remapper;

pub const Topology = struct {
    lapic: u64,
    enabled: [max_cpus]bool = @splat(false),
    count: usize = 0,
    io: [16]Controller = undefined,
    controllers: usize = 0,
    overrides: [16]?Route = @splat(null),
    windows: [16]Window = undefined,
    window_count: usize = 0,
    pm_timer: u16 = 0,
    keyboard: bool = false,
    remappers: remapping.Plans = .{},
    routes: ?aml.Routes = null,
    sci: u16 = 0,

    pub fn ioSource(self: *const Topology, address: u64, controller: u8) u32 {
        // GSIの担当は番地で分かっても、IDが重なるとDMARの要求元を一意に選べない。
        // この場合は該当するINTxだけを閉じ、他の配線と起動には影響させない。
        var count: usize = 0;
        for (self.io[0..self.controllers]) |io| count += @intFromBool(io.id == controller);
        if (count != 1) return remapping.no_source;
        return self.remappers.ioSource(address, controller);
    }

    pub fn pciGsi(self: *const Topology, id: u64, pin: u8, q35: bool) u8 {
        if (id >= 256 or pin == 0 or pin > 4) return 0;
        // PCIのInterrupt LineはPIC側の番号の場合がある。配線を確定できる
        // ルートだけを使い、ISA上書きやACPIのSCIに同じ線を渡さない。
        const slot: u8 = @intCast(id >> 3);
        const gsi = if (self.routes) |*routes| routes[slot][pin - 1] else if (q35 and slot < 25)
            20 + ((slot + pin - 1) & 3)
        else
            return 0;
        if (gsi == self.sci) return 0;
        for (self.overrides) |entry| {
            if (entry) |irq| if (irq.gsi == gsi) return 0;
        }
        return gsi;
    }

    pub fn route(self: *const Topology, irq: u4) Route {
        return self.overrides[irq] orelse .{ .gsi = irq, .low = false, .level = false };
    }

    fn processor(self: *Topology, id: u32, flags: u32) !void {
        if (flags & 1 == 0) return;
        if (id >= max_cpus) return error.RequiresX2Apic;
        if (self.enabled[id]) return error.DuplicateProcessor;
        self.enabled[id] = true;
        self.count += 1;
    }
};

fn read(comptime T: type, bytes: []const u8, offset: usize) T {
    return std.mem.readInt(T, bytes[offset..][0..@sizeOf(T)], .little);
}

fn checksum(bytes: []const u8) !void {
    var sum: u8 = 0;
    for (bytes) |b| sum +%= b;
    if (sum != 0) return error.AcpiChecksum;
}

fn pmTimer(table: []const u8) u16 {
    // HW_REDUCED_ACPIの機種には固定レジスタがない。MMIOや可変幅のGASは
    // ポート番号に読み替えず、別の較正基準を使う。
    if (table.len < 116 or table[91] != 4 or read(u32, table, 112) & (1 << 20) != 0) return 0;
    var port: u64 = read(u32, table, 76);
    if (table.len >= 220 and read(u64, table, 212) != 0) {
        if (table[208] != 1 or (table[209] != 24 and table[209] != 32) or
            table[210] != 0 or (table[211] != 0 and table[211] != 3)) return 0;
        port = read(u64, table, 212);
    }
    return if (port <= 0xfffc and port % 4 == 0) @intCast(port) else 0;
}

fn madt(bytes: []const u8) !Topology {
    if (bytes.len < 44) return error.ShortMadt;
    var result = Topology{ .lapic = read(u32, bytes, 36) };
    var replaced = false;
    var rest = bytes[44..];
    while (rest.len != 0) {
        // 長さ0での無限ループと、次の項目からの読込みを同時に防ぐ。
        if (rest.len < 2 or rest[1] < 2 or rest[1] > rest.len) return error.MadtLength;
        const item = rest[0..rest[1]];
        rest = rest[item.len..];
        switch (item[0]) {
            0 => {
                if (item.len < 8) return error.MadtLength;
                try result.processor(item[3], read(u32, item, 4));
            },
            1 => {
                if (item.len < 12) return error.MadtLength;
                if (result.controllers == result.io.len) return error.TooManyIoApics;
                const addr = read(u32, item, 4);
                const first = read(u32, item, 8);
                if (addr == 0 or addr % map.page != 0) return error.IoApicAddress;
                for (result.io[0..result.controllers]) |old|
                    if (addr == old.address or first == old.first) return error.DuplicateIoApic;
                result.io[result.controllers] = .{ .address = addr, .first = first, .id = item[2] };
                result.controllers += 1;
            },
            2 => {
                if (item.len < 10) return error.MadtLength;
                const irq = item[3];
                const flags = read(u16, item, 8);
                if (item[2] != 0 or irq >= 16 or result.overrides[irq] != null or
                    flags & 3 == 2 or flags & 12 == 8 or flags > 15) return error.BadOverride;
                result.overrides[irq] = .{ .gsi = read(u32, item, 4), .low = flags & 3 == 3, .level = flags & 12 == 12 };
            },
            5 => {
                if (item.len < 12 or replaced) return error.BadLapicOverride;
                result.lapic = read(u64, item, 4);
                replaced = true;
            },
            9 => {
                if (item.len < 16) return error.MadtLength;
                try result.processor(read(u32, item, 4), read(u32, item, 8));
            },
            else => {},
        }
    }
    if (result.lapic == 0 or result.lapic % map.page != 0 or result.controllers == 0 or result.count == 0)
        return error.IncompleteMadt;
    for (result.io[0..result.controllers]) |io|
        if (io.address == result.lapic) return error.DuplicateApicAddress;
    return result;
}

fn mcfg(t: *Topology, bytes: []const u8) !void {
    if (bytes.len < 60 or (bytes.len - 44) % 16 != 0) return error.McfgLength;
    var offset: usize = 44;
    while (offset < bytes.len) : (offset += 16) {
        if (t.window_count == t.windows.len) return error.TooManySegments;
        const w = Window{
            .base = read(u64, bytes, offset),
            .segment = read(u16, bytes, offset + 8),
            .first = bytes[offset + 10],
            .last = bytes[offset + 11],
        };
        if (w.first > w.last or w.base == 0 or w.base % (1 << 20) != 0 or
            w.base > std.math.maxInt(u64) - ((@as(u64, w.last) + 1) << 20)) return error.McfgRange;
        for (t.windows[0..t.window_count]) |other| {
            if (w.range().intersects(other.range()) or
                (w.segment == other.segment and w.first <= other.last and other.first <= w.last))
                return error.DuplicateEcam;
        }
        t.windows[t.window_count] = w;
        t.window_count += 1;
    }
}

const dmar = remapping.dmar;
const ivrs = remapping.ivrs;

pub const Tables = struct {
    offset: u64,
    ranges: []const map.Entry,

    // ローダーがACPI用に確保して写像した範囲だけを辿る。長さフィールドを
    // 読むための最小範囲と、その値を使う全体の範囲を別々に検証する。
    fn view(self: Tables, physical: u64, len: usize) ![]const u8 {
        const address = std.math.add(u64, physical, self.offset) catch return error.AcpiAddress;
        if (address == 0 or len > std.math.maxInt(u64) - address) return error.AcpiAddress;
        for (self.ranges) |r| {
            if (r.kind != 2 and r.kind != 3 and r.kind != 8) continue;
            if (physical >= r.base and len <= r.length and physical - r.base <= r.length - len)
                return @as([*]const u8, @ptrFromInt(address))[0..len];
        }
        return error.AcpiAddress;
    }

    fn table(self: Tables, pa: u64) ![]const u8 {
        const header = try self.view(pa, 36);
        const length = read(u32, header, 4);
        if (length < header.len or length > 1024 * 1024) return error.AcpiLength;
        const bytes = try self.view(pa, length);
        try checksum(bytes);
        return bytes;
    }

    pub fn parse(self: Tables, rsdp: u64) !Topology {
        if (rsdp < self.offset) return error.AcpiAddress;
        const physical = rsdp - self.offset;
        const first = try self.view(physical, 20);
        if (!std.mem.eql(u8, first[0..8], "RSD PTR ")) return error.InvalidRsdp;
        try checksum(first);
        var addr: u64 = read(u32, first, 16);
        var width: usize = 4;
        if (first[15] >= 2) {
            const ext = try self.view(physical, 36);
            const size = read(u32, ext, 20);
            if (size < 36 or size > map.page) return error.AcpiLength;
            try checksum(try self.view(physical, size));
            const xsdt = read(u64, ext, 24);
            if (xsdt != 0) {
                addr = xsdt;
                width = 8;
            }
        }
        const root = try self.table(addr);
        if (!std.mem.eql(u8, root[0..4], if (width == 8) "XSDT" else "RSDT") or
            (root.len - 36) % width != 0) return error.InvalidRootTable;
        var apic: ?u64 = null;
        var pci: ?u64 = null;
        var iommu: ?u64 = null;
        var fadt: ?u64 = null;
        var pos: usize = 36;
        while (pos < root.len) : (pos += width) {
            const pa: u64 = if (width == 8) read(u64, root, pos) else read(u32, root, pos);
            const sig = try self.view(pa, 4);
            if (std.mem.eql(u8, sig, "FACP")) {
                // 較正の補助情報だけに使う。重複や破損があればポートを使わない。
                fadt = if (fadt == null) pa else 0;
                continue;
            }
            const target = if (std.mem.eql(u8, sig, "APIC"))
                &apic
            else if (std.mem.eql(u8, sig, "MCFG"))
                &pci
            else if (std.mem.eql(u8, sig, "DMAR") or std.mem.eql(u8, sig, "IVRS"))
                &iommu
            else
                continue;
            if (target.* != null) return error.DuplicateAcpiTable;
            target.* = pa;
        }
        var result = try madt(try self.table(apic orelse return error.MissingMadt));
        if (fadt) |pa| {
            const f = if (pa != 0) self.table(pa) catch &.{} else &.{};
            result.pm_timer = pmTimer(f);
            if (f.len >= 48) result.sci = read(u16, f, 46);
            // FADT revision 3より前はIA-PC_BOOT_ARCHが予約領域。
            result.keyboard = f.len >= 116 and f[8] >= 3 and read(u16, f, 109) & 2 != 0;
            var addr_dsdt: u64 = if (f.len >= 44) read(u32, f, 40) else 0;
            if (f.len >= 148 and read(u64, f, 140) != 0) addr_dsdt = read(u64, f, 140);
            const dsdt = self.table(addr_dsdt) catch &.{};
            const body = if (dsdt.len >= 36 and std.mem.eql(u8, dsdt[0..4], "DSDT")) dsdt[36..] else &.{};
            @import("power.zig").prepare(f, body);
            result.routes = aml.pciRoutes(body) catch null;
        }
        if (pci) |pa| try mcfg(&result, try self.table(pa));
        if (iommu) |pa| {
            const unit = try self.table(pa);
            if (std.mem.eql(u8, unit[0..4], "IVRS")) {
                const amd = try ivrs(unit);
                result.remappers.units[0] = amd;
                result.remappers.count = @intFromBool(amd.address != 0);
            } else {
                result.remappers = try dmar(unit);
            }
        }
        return result;
    }
};

test "PCI routes exclude SCI, ISA overrides, invalid pins and non-root functions" {
    var t = Topology{ .lapic = 0xfee00000 };
    try std.testing.expectEqual(21, t.pciGsi(5 * 8, 1, true));
    try std.testing.expectEqual(0, t.pciGsi(5 * 8, 1, false));
    t.routes = @splat(@splat(0));
    t.routes.?[5] = .{ 27, 28, 29, 120 };
    t.sci = 28;
    t.overrides[9] = .{ .gsi = 29, .level = true, .low = true };
    try std.testing.expectEqual(27, t.pciGsi(5 * 8 + 3, 1, false));
    try std.testing.expectEqual(120, t.pciGsi(5 * 8, 4, false));
    for ([_]u8{ 0, 2, 3, 5 }) |pin| try std.testing.expectEqual(0, t.pciGsi(5 * 8, pin, true));
    try std.testing.expectEqual(0, t.pciGsi(0x128, 1, true));
}

test "MADT handles sparse IDs, disabled CPUs, ISA overrides and corrupt records" {
    var bytes = [_]u8{0} ** 36 ++ [_]u8{
        0, 0,  0xe0, 0xfe, 1,  0,  0,    0,
        0, 8,  0,    7,    1,  0,  0,    0,
        0, 8,  1,    3,    0,  0,  0,    0,
        1, 12, 1,    0,    0,  0,  0xc0, 0xfe,
        0, 0,  0,    0,    2,  10, 0,    0,
        2, 0,  0,    0,    15, 0,
    };
    const t = try madt(&bytes);
    try std.testing.expectEqual(1, t.io[0].id);
    const duplicate = bytes ++ [_]u8{ 1, 12, 1, 0, 0, 0x10, 0xc0, 0xfe, 24, 0, 0, 0 };
    var shared = try madt(&duplicate);
    shared.remappers.io[0] = .{ .address = 0xfed90000, .controller = 1, .requester = 0xff00 };
    shared.remappers.io_count = 1;
    try std.testing.expectEqual(remapping.no_source, shared.ioSource(0xfed90000, 1));
    shared.io[1].id = 2;
    try std.testing.expectEqual(0xff00, shared.ioSource(0xfed90000, 1));
    try std.testing.expect(t.enabled[7] and !t.enabled[3] and t.count == 1);
    try std.testing.expect(t.route(0).gsi == 2 and t.route(0).level and t.route(0).low);
    try std.testing.expect(t.route(4).gsi == 4 and !t.route(4).level);
    try std.testing.expectError(error.MadtLength, madt(bytes[0 .. bytes.len - 1]));
    bytes[55] = 7;
    bytes[56] = 1;
    try std.testing.expectError(error.DuplicateProcessor, madt(&bytes));
    bytes[45] = 0;
    try std.testing.expectError(error.MadtLength, madt(&bytes));
}

test "ACPI rejects bad checksums, out of range and wrapped physical addresses" {
    const bytes = [_]u8{1} ** 36;
    const tables = Tables{ .offset = @intFromPtr(&bytes), .ranges = &.{.{ .base = 0, .length = 36, .kind = 2 }} };
    try std.testing.expectError(error.AcpiChecksum, checksum(try tables.view(0, 36)));
    try std.testing.expectError(error.AcpiAddress, tables.view(1, 36));
    try std.testing.expectError(error.AcpiAddress, tables.view(std.math.maxInt(u64), 36));
}

fn seal(bytes: []u8, index: usize) void {
    bytes[index] = 0;
    var sum: u8 = 0;
    for (bytes) |b| sum +%= b;
    bytes[index] = 0 -% sum;
}

test "RSDP selects XSDT or RSDT and verifies each table before MADT parsing" {
    // 同一の疑似物理領域に両方のルートを置く。XSDTが壊れていれば、
    // 有効なRSDTで失敗を隠さず拒否する。
    var area = [_]u8{0} ** 256;
    const start = @intFromPtr(&area);
    const tables = Tables{ .offset = start, .ranges = &.{.{ .base = 0, .length = area.len, .kind = 2 }} };
    const rsdp = area[0..36];
    @memcpy(rsdp[0..8], "RSD PTR ");
    rsdp[15] = 2;
    rsdp[16] = 48;
    rsdp[20] = rsdp.len;
    rsdp[24] = 96;
    seal(rsdp[0..20], 8);
    seal(rsdp, 32);
    const rsdt = area[48..88];
    @memcpy(rsdt[0..4], "RSDT");
    rsdt[4] = rsdt.len;
    rsdt[36] = 144;
    seal(rsdt, 9);
    const xsdt = area[96..140];
    @memcpy(xsdt[0..4], "XSDT");
    xsdt[4] = xsdt.len;
    xsdt[36] = 144;
    seal(xsdt, 9);
    const apic = area[144..216];
    @memcpy(apic[0..4], "APIC");
    apic[4] = apic.len;
    std.mem.writeInt(u32, apic[36..40], 0xfee00000, .little);
    apic[44] = 9;
    apic[45] = 16;
    apic[48] = 17;
    apic[52] = 1;
    apic[60] = 1;
    apic[61] = 12;
    std.mem.writeInt(u32, apic[64..68], 0xfec00000, .little);
    seal(apic, 9);
    try std.testing.expect((try tables.parse(start)).enabled[17]);
    xsdt[9] +%= 1;
    try std.testing.expectError(error.AcpiChecksum, tables.parse(start));
    rsdp[24] = 0;
    try std.testing.expectError(error.AcpiChecksum, tables.parse(start));
    seal(rsdp, 32);
    try std.testing.expect((try tables.parse(start)).enabled[17]);
    apic[48] = 255;
    try std.testing.expectError(error.AcpiChecksum, tables.parse(start));
    seal(apic, 9);
    try std.testing.expectError(error.RequiresX2Apic, tables.parse(start));
    apic[48] = 0;
    std.mem.writeInt(u32, apic[64..68], 0xfee00000, .little);
    seal(apic, 9);
    try std.testing.expectError(error.DuplicateApicAddress, tables.parse(start));
    rsdt[36] = 255;
    seal(rsdt, 9);
    try std.testing.expectError(error.AcpiAddress, tables.parse(start));
}

test "MCFG preserves bus numbers and rejects aliases, overlaps and overflow" {
    var data = [_]u8{0} ** 76;
    var t = Topology{ .lapic = 0xfee00000 };
    std.mem.writeInt(u64, data[44..52], 0xb0000000, .little);
    data[54] = 3;
    data[55] = 4;
    try mcfg(&t, data[0..60]);
    try std.testing.expectEqual(map.Range{ .start = 0xb0300000, .end = 0xb0500000 }, t.windows[0].range());
    try std.testing.expectError(error.McfgLength, mcfg(&t, data[0..59]));
    data[52] = 1;
    try std.testing.expectError(error.DuplicateEcam, mcfg(&t, data[0..60]));
    data[52] = 0;
    data[47] = 0xc0;
    try std.testing.expectError(error.DuplicateEcam, mcfg(&t, data[0..60]));
    data[55] = 2;
    try std.testing.expectError(error.McfgRange, mcfg(&t, data[0..60]));
    data[55] = 4;
    std.mem.writeInt(u64, data[44..52], 0xfffffffffff00000, .little);
    try std.testing.expectError(error.McfgRange, mcfg(&t, data[0..60]));
}

test "FADT selects a four-byte PM timer and rejects unrepresentable ports" {
    var data = [_]u8{0} ** 220;
    data[91] = 4;
    std.mem.writeInt(u32, data[76..80], 0x1808, .little);
    try std.testing.expectEqual(0x1808, pmTimer(data[0..116]));
    data[208..212].* = .{ 1, 32, 0, 3 };
    std.mem.writeInt(u64, data[212..220], 0x608, .little);
    try std.testing.expectEqual(0x608, pmTimer(&data));
    data[208] = 0;
    try std.testing.expectEqual(0, pmTimer(&data));
    data[208] = 1;
    data[214] = 1;
    try std.testing.expectEqual(0, pmTimer(&data));
    data[214] = 0;
    data[114] = 16;
    try std.testing.expectEqual(0, pmTimer(&data));
    try std.testing.expectEqual(0, pmTimer(data[0..91]));
}

test "DMAR records exact requester IDs and rejects incomplete scopes" {
    var data = [_]u8{0} ** 48 ++ [_]u8{
        0, 0, 32,   0,    0, 0,   0, 0,
        0, 0, 0xd9, 0xfe, 0, 0,   0, 0,
        1, 8, 0,    0,    0, 0,   9, 3,
        3, 8, 0,    0,    0, 255, 0, 0,
    };
    try std.testing.expectEqual(0, (try dmar(&data)).count);
    data[37] = 1;
    const plans = try dmar(&data);
    const unit = plans.units[0];
    try std.testing.expectEqual(0xfed90000, unit.address);
    try std.testing.expectEqual(0xff00, plans.ioSource(unit.address, 0));
    try std.testing.expectEqual(remapping.no_source, plans.ioSource(unit.address, 1));
    var pair = data ++ [_]u8{ 3, 8, 0, 0, 1, 254, 0, 0 };
    pair[50] = 40;
    const routes = try dmar(&pair);
    try std.testing.expectEqual(0xfe00, routes.ioSource(unit.address, 1));
    try std.testing.expectEqual(0xff00, routes.ioSource(unit.address, 0));
    pair[84] = 0;
    try std.testing.expectEqual(0, (try dmar(&pair)).count);
    try std.testing.expectEqual(@as(u64, 1) << 11, unit.sources[1]);
    try std.testing.expect(!unit.coversPort(0x4b) and !unit.covers(0x100));
    data[64] = 2;
    const bridge = (try dmar(&data)).units[0];
    try std.testing.expect(bridge.coversPort(0x4b) and !bridge.coversPort(0x4a));
    try std.testing.expect(bridge.covers(0x100) and !bridge.covers(0x101) and !bridge.covers(0x4b));
    try std.testing.expect(!bridge.covers(0xff00));
    // 二次バスのBDFをルート用の256ビット集合の添字には使えない。
    data[69] = 255;
    try std.testing.expectEqual(0, (try dmar(&data)).count);
    data[64] = 1;
    try std.testing.expectEqual(0, (try dmar(&data)).count);
    data[69] = 0;
    try std.testing.expectError(error.DmarLength, dmar(data[0..79]));
    data[65] = 0;
    try std.testing.expectError(error.DmarScope, dmar(&data));
    data[65] = 8;
    data[71] = 8;
    try std.testing.expectError(error.DmarScope, dmar(&data));
}

test "IVRS covers exact BDFs, ranges and excludes both sides of an alias" {
    var data = [_]u8{0} ** 48 ++ [_]u8{
        0x10, 0,    44,   0,    0,    0,  0, 0,
        0,    0,    0xd8, 0xfe, 0,    0,  0, 0,
        0,    0,    0,    0,    0,    0,  0, 0,
        2,    40,   0,    0,    3,    63, 0, 0,
        4,    65,   0,    0,    0x48, 0,  0, 0,
        0,    0xf8, 0,    1,
    };
    const unit = try ivrs(&data);
    try std.testing.expect(unit.amd and unit.address == 0xfed80000);
    try std.testing.expectEqual(0xf8, unit.ioapic);
    try std.testing.expectEqual([4]u64{ (1 << 40) | (1 << 63), 3, 0, 0 }, unit.sources);
    try std.testing.expectError(error.IvrsLength, ivrs(data[0..91]));
    data[50] = 43;
    try std.testing.expectError(error.IvrsEntry, ivrs(data[0..91]));
    data[50] = 36;
    try std.testing.expectEqual(0, (try ivrs(data[0..84])).address);
    data[50] = 44;
    data[81] = 62;
    try std.testing.expectError(error.IvrsEntry, ivrs(&data));
    data[81] = 65;
    data[80] = 0;
    try std.testing.expectError(error.IvrsEntry, ivrs(&data));
    data[80] = 4;
    data[72] = 0x42; // 別名を一部だけ許可すると元と別名の両方から到達できてしまう。
    data[76..80].* = .{ 0, 65, 0, 0 };
    data[80] = 2;
    try std.testing.expectEqual([4]u64{ 0, 0, 0, 0 }, (try ivrs(&data)).sources);
    data[56] = 1;
    try std.testing.expectError(error.IvrsAddress, ivrs(&data));
}

test "NEC DMAR isolates the default DRHD from the graphics RMRR and Thunderbolt ports" {
    var data = @import("firmware").nec;
    try checksum(&data);
    const plans = try dmar(&data);
    try std.testing.expectEqual(3, plans.count);
    const unit = plans.units[0];
    for (plans.units[1..3], 0..) |port, i| {
        const id: u16 = @intCast(0x38 + i);
        try std.testing.expectEqual(0xfed84000 + i * 4096, port.address);
        try std.testing.expect(port.coversPort(id) and !port.coversPort(id ^ 1));
        try std.testing.expect(!port.covers(0x10) and !port.covers(0xa0));
        try std.testing.expect(port.covers(0x100) and !port.covers(0x101));
    }
    try std.testing.expectEqual(0xfed91000, unit.address);
    try std.testing.expectEqual(0xf7, plans.ioSource(unit.address, 2));
    try std.testing.expectEqual(remapping.no_source, plans.ioSource(plans.units[1].address, 2));
    try std.testing.expect(unit.covers(0xa0) and unit.covers(0x30) and unit.covers(0x100));
    try std.testing.expect(unit.coversPort(0x30) and !unit.coversPort(0x38) and !unit.coversPort(0x39));
    for ([_]u16{ 0x10, 0x38, 0x39, 0xf6, 0xf7 }) |id| try std.testing.expect(!unit.covers(id));

    // 同一のポートや同一レジスタを指すDRHDが二つあれば担当を決めない。
    data[119] = 0;
    try std.testing.expectEqual(0, (try dmar(&data)).count);
    data[119] = 1;
    data[105] = 0x40;
    try std.testing.expectEqual(0, (try dmar(&data)).count);
    data[105] = 0x50;

    // 同じ予約を既定ユニットのUSBに移せば、予約内容を引き継げないため起動対象外。
    data[182] = 0x14;
    try std.testing.expectEqual(0, (try dmar(&data)).count);
    data[182] = 2;
    data[160] = 1;
    try std.testing.expectError(error.DmarReservation, dmar(&data));
    data[160] = 0;
    data[52] = 1;
    try std.testing.expectEqual(0, (try dmar(&data)).count);
}

test "B550 IVRS selects the new header, preserves both IOAPICs and masks aliases" {
    const data = @import("firmware").b550;
    try checksum(&data);
    const unit = try ivrs(&data);
    try std.testing.expect(unit.amd and unit.address == 0xfd500000);
    try std.testing.expect(unit.covers(8) and unit.covers(0xfe00));
    for ([_]u16{ 1, 7, 0xa0, 0xa5, 0xff00 }) |id| try std.testing.expect(!unit.covers(id));
    try std.testing.expectEqual(2, unit.count);
    try std.testing.expectEqual(0xd7, unit.specials[0].settings);
    try std.testing.expectEqual(1, unit.specials[0].kind);
    try std.testing.expectEqual(1, unit.specials[1].id);
    // 旧形式の規則だけを書き換えても優先するIVHDの意味は変化しない。
    var changed = data;
    changed[73] = 80;
    try std.testing.expect((try ivrs(&changed)).covers(8));
    changed[124] = 3;
    try std.testing.expectEqual(0, (try ivrs(&changed)).address);
}
