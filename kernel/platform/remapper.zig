const std = @import("std");
const map = @import("map.zig");

pub const no_source = 0x10000;
const Special = extern struct { id: u16, settings: u8, kind: u8 };
const Set = [4]u64;
const all: Set = @splat(std.math.maxInt(u64));

// pci.hと共有する起動時の確定情報。ルートの全機能と、直結PCIeポートの
// 二次バスの00.0だけを表現する。実際の配線と機能の独立性は列挙後に調べる。
pub const Remapper = extern struct {
    address: u64 = 0,
    sources: Set = @splat(0),
    secondary: Set = @splat(0),
    ports: Set = @splat(0),
    ioapic: u32 = no_source,
    amd: bool = false,
    flags: u8 = 0,
    count: u16 = 0,
    specials: [32]Special = @splat(.{ .id = 0, .settings = 0, .kind = 0 }),

    pub fn bytes(self: *const Remapper) u64 {
        return if (self.amd) 4 * map.page else map.page;
    }

    pub fn covers(self: *const Remapper, id: u16) bool {
        if (id >= 256 and id & 255 != 0) return false;
        const bit = if (id < 256) id else id >> 8;
        const mask = if (id < 256) &self.sources else &self.secondary;
        return mask[bit / 64] & (@as(u64, 1) << @truncate(bit)) != 0;
    }

    pub fn coversPort(self: *const Remapper, id: u16) bool {
        return id < 256 and self.ports[id / 64] & (@as(u64, 1) << @truncate(id)) != 0;
    }

    fn checkAddress(self: *const Remapper) bool {
        return self.address != 0 and self.address % self.bytes() == 0 and
            self.address <= std.math.maxInt(u64) - self.bytes();
    }

    fn add(self: *Remapper, id: u16) void {
        if (id < 256) set(&self.sources, id) else if (id & 255 == 0) set(&self.secondary, id >> 8);
    }

    fn exclude(self: *Remapper, blocked: *const Remapper) void {
        for (0..4) |i| {
            self.sources[i] &= ~blocked.sources[i];
            self.secondary[i] &= ~blocked.secondary[i];
            self.ports[i] &= ~blocked.sources[i];
        }
    }
};

fn set(bits: *Set, id: u16) void {
    bits[id / 64] |= @as(u64, 1) << @truncate(id);
}

fn read(comptime T: type, data: []const u8, at: usize) T {
    return std.mem.readInt(T, data[at..][0..@sizeOf(T)], .little);
}

// DRHDは選別で順序が変わる。MADTのIDに対応する要求元は、担当レジスタの
// 物理番地に結び付けておけば、除外したDRHDの経路を他のユニットへ渡さない。
const IoSource = struct { address: u64, controller: u8, requester: u16 };

pub const Plans = struct {
    units: [16]Remapper = @splat(.{}),
    count: usize = 0,
    io: [16]IoSource = undefined,
    io_count: usize = 0,

    pub fn active(self: *const Plans) []const Remapper {
        return self.units[0..self.count];
    }

    pub fn ioSource(self: *const Plans, address: u64, controller: u8) u32 {
        for (self.io[0..self.io_count]) |s| {
            if (s.address == address and s.controller == controller) return s.requester;
        }
        return no_source;
    }

    fn bindIo(self: *Plans, address: u64, controller: u8, requester: u16) bool {
        if (self.io_count == self.io.len) return false;
        for (self.io[0..self.io_count]) |s| {
            if (s.controller == controller) return false;
        }
        self.io[self.io_count] = .{ .address = address, .controller = controller, .requester = requester };
        self.io_count += 1;
        return true;
    }
};

const Dmar = struct {
    plans: Plans = .{},
    fallback: ?usize = null,
    reserved: Set = @splat(0),
    endpoints: Set = @splat(0),
    blocked: Remapper = .{},
    special: Remapper = .{},
    supported: bool = true,

    fn scopes(self: *Dmar, data: []const u8, unit: ?*Remapper) !void {
        var rest = data;
        while (rest.len != 0) {
            if (rest.len < 8 or rest[1] < 8 or rest[1] % 2 != 0 or rest[1] > rest.len)
                return error.DmarScope;
            const scope = rest[0..rest[1]];
            rest = rest[scope.len..];
            var pos: usize = 6;
            while (pos < scope.len) : (pos += 2) {
                if (scope[pos] >= 32 or scope[pos + 1] >= 8) return error.DmarScope;
            }
            const id = @as(u16, scope[5]) << 8 | scope[6] << 3 | scope[7];
            const direct = scope.len == 8 and scope[5] == 0;
            if (unit) |u| {
                switch (scope[0]) {
                    1, 2 => {
                        // 同じポート配下に異なる担当が混在する経路はこの表現では区別できない。
                        if (!direct or self.blocked.covers(id)) {
                            self.supported = false;
                            continue;
                        }
                        self.blocked.add(id);
                        if (scope[0] == 1) {
                            u.add(id);
                            set(&self.endpoints, id);
                        } else {
                            // 種別2は配下全体の指定。実際の二次バス番号はPCI列挙後に
                            // このポートのSecondary/Subordinateと照合する。
                            set(&u.ports, id);
                            u.secondary = all;
                        }
                    },
                    3, 4 => {
                        if (scope.len != 8) self.supported = false;
                        self.special.add(id);
                        if (scope[0] == 3 and !self.plans.bindIo(u.address, scope[4], id))
                            self.supported = false;
                    },
                    else => self.supported = false,
                }
            } else {
                // RMRRは別ユニットに明示的に所属する単一機能だけを除外できる。
                if (!direct or scope[0] != 1) self.supported = false else set(&self.reserved, id);
            }
        }
    }

    fn hardware(self: *Dmar, data: []const u8) !void {
        if (data.len < 16) return error.DmarLength;
        if (read(u16, data, 6) != 0) return;
        var unit = Remapper{ .address = read(u64, data, 8) };
        if (!unit.checkAddress()) return error.DmarAddress;
        try self.scopes(data[16..], &unit);
        if (data[4] & 1 != 0) {
            if (self.fallback != null or !std.mem.allEqual(u64, &unit.sources, 0) or
                !std.mem.allEqual(u64, &unit.ports, 0)) self.supported = false;
            self.fallback = self.plans.count;
        }
        if (self.plans.count == self.plans.units.len) {
            self.supported = false;
            return;
        }
        self.plans.units[self.plans.count] = unit;
        self.plans.count += 1;
    }

    fn reservation(self: *Dmar, data: []const u8) !void {
        if (data.len < 32) return error.DmarLength;
        if (read(u16, data, 6) != 0) return;
        const lo = read(u64, data, 8);
        const hi = read(u64, data, 16);
        if (lo > hi or lo % map.page != 0 or hi % map.page != map.page - 1) return error.DmarReservation;
        try self.scopes(data[24..], null);
    }

    fn select(self: *Dmar) Plans {
        if (!self.supported) return .{};
        for (self.reserved, self.endpoints) |rmrr, explicit| {
            if (rmrr & ~explicit != 0) return .{};
        }
        if (self.fallback) |i| {
            // 明示された機能は、その担当を起動しない場合も既定側に戻さない。
            const unit = &self.plans.units[i];
            unit.sources = all;
            unit.secondary = all;
            unit.ports = all;
            unit.exclude(&self.blocked);
            std.mem.swap(Remapper, &self.plans.units[0], unit);
        }
        var used: usize = 0;
        units: for (self.plans.active()) |item| {
            // RMRRを引き継げないユニットのレジスタには触れない。
            for (item.sources, self.reserved) |mask, reserved|
                if (mask & reserved != 0) continue :units;
            self.plans.units[used] = item;
            self.plans.units[used].exclude(&self.special);
            used += 1;
        }
        self.plans.count = used;
        return self.plans;
    }
};

pub fn dmar(bytes: []const u8) !Plans {
    if (bytes.len < 48) return error.DmarLength;
    var group = Dmar{ .supported = bytes[37] & 1 != 0 };
    var rest = bytes[48..];
    while (rest.len != 0) {
        if (rest.len < 4) return error.DmarLength;
        const size = read(u16, rest, 2);
        if (size < 4 or size > rest.len) return error.DmarLength;
        const record = rest[0..size];
        rest = rest[size..];
        switch (read(u16, record, 0)) {
            0 => try group.hardware(record),
            1 => try group.reservation(record),
            // ATSを有効にせず、NUMA配置にも使わない。補助情報はDRHDの所属を変えない。
            2 => if (size < 8) return error.DmarLength,
            3 => if (size != 20) return error.DmarLength,
            else => group.supported = false,
        }
    }
    // 他のセグメントや予約で除外されたDRHDとのレジスタ共有も認めない。
    for (group.plans.active()) |unit| {
        var matches: usize = 0;
        rest = bytes[48..];
        while (rest.len != 0) {
            if (read(u16, rest, 0) == 0 and read(u64, rest, 8) == unit.address) matches += 1;
            rest = rest[read(u16, rest, 2)..];
        }
        if (matches != 1) return .{};
    }
    return group.select();
}

// 同じIOMMUの旧形式と新形式が併記される。二重に初期化したり旧形式の対象を
// 新形式に足したりせず、位置・BDF・能力レジスタが一致する最上位の記述を一つ使う。
fn selectIvhd(data: []const u8) !?[]const u8 {
    var rest = data;
    var chosen: ?[]const u8 = null;
    var supported = true;
    while (rest.len != 0) {
        if (rest.len < 4) return error.IvrsLength;
        const len = read(u16, rest, 2);
        if (len < 4 or len > rest.len) return error.IvrsLength;
        const block = rest[0..len];
        rest = rest[len..];
        const header: usize = switch (block[0]) {
            0x10 => 24,
            0x11, 0x40 => 40,
            else => {
                supported = false;
                continue;
            },
        };
        if (len < header) return error.IvrsLength;
        if (read(u16, block, 16) != 0) supported = false;
        if (chosen) |prior| {
            if (!std.mem.eql(u8, prior[4..18], block[4..18])) supported = false;
            if (block[0] == prior[0] and !std.mem.eql(u8, block, prior)) supported = false;
            if (block[0] <= prior[0]) continue;
        }
        chosen = block;
    }
    return if (supported) chosen else null;
}

const Ivhd = struct {
    unit: Remapper,
    blocked: Remapper = .{},
    supported: bool = true,

    fn special(self: *Ivhd, id: u16, settings: u8, kind: u8) void {
        self.blocked.add(id);
        if (kind == 1 and self.unit.ioapic == no_source) self.unit.ioapic = id;
        // HPETとIOAPICが同じ要求元を共有する場合はSysMgtと割込みの両方を残す。
        for (self.unit.specials[0..self.unit.count]) |*s| {
            if (s.id != id) continue;
            if (s.settings != 0 and settings != 0 and s.settings != settings) self.supported = false;
            if (settings != 0) s.settings = settings;
            if (kind == 1) s.kind = kind;
            return;
        }
        if (self.unit.count == self.unit.specials.len) {
            self.supported = false;
            return;
        }
        self.unit.specials[self.unit.count] = .{ .id = id, .settings = settings, .kind = kind };
        self.unit.count += 1;
    }

    fn apply(self: *Ivhd, entry: []const u8, first: u16, last: u16) !void {
        if (first > last) return error.IvrsEntry;
        if (entry[3] != 0) self.supported = false;
        const alias = entry[0] == 0x42 or entry[0] == 0x43;
        if (alias) {
            if (entry[4] != 0 or entry[7] != 0) return error.IvrsEntry;
            self.blocked.add(read(u16, entry, 5));
        }
        if ((entry[0] == 0x46 or entry[0] == 0x47) and read(u32, entry, 4) & 0x7fffffff != 0)
            return error.IvrsEntry;
        // 別名は範囲と転送先を両方除外する。記述の順序が変わっても再許可しない。
        const targets = if (alias) &self.blocked else &self.unit;
        var id = first;
        while (id < 256 and id <= last) : (id += 1) targets.add(id);
        var bus = (@as(u32, first) + 255) >> 8;
        while (bus <= last >> 8) : (bus += 1) targets.add(@intCast(bus << 8));
    }

    fn devices(self: *Ivhd, data: []const u8) !void {
        var rest = data;
        while (rest.len != 0) {
            const kind = rest[0];
            const size: usize = if (kind < 0x40) 4 else 8;
            if (rest.len < size) return error.IvrsEntry;
            const entry = rest[0..size];
            rest = rest[size..];
            const id = read(u16, entry, 1);
            switch (kind) {
                0, 0x40 => {
                    if ((data.len - rest.len) % size != 0 or !std.mem.allEqual(u8, entry[1..], 0))
                        return error.IvrsEntry;
                },
                1 => try self.apply(entry, 0, 0xffff),
                2, 0x42, 0x46 => try self.apply(entry, id, id),
                3, 0x43, 0x47 => {
                    if (rest.len < 4 or rest[0] != 4 or rest[3] != 0) return error.IvrsEntry;
                    try self.apply(entry, id, read(u16, rest, 1));
                    rest = rest[4..];
                },
                0x48 => {
                    if (entry[7] != 1 and entry[7] != 2) self.supported = false;
                    self.special(read(u16, entry, 5), entry[3], entry[7]);
                },
                4 => return error.IvrsEntry,
                else => {
                    self.supported = false;
                    return;
                },
            }
        }
    }
};

pub fn ivrs(bytes: []const u8) !Remapper {
    if (bytes.len < 48) return error.IvrsLength;
    const desc = try selectIvhd(bytes[48..]) orelse return .{};
    var plan = Ivhd{ .unit = .{ .address = read(u64, desc, 8), .amd = true, .flags = desc[1] } };
    if (!plan.unit.checkAddress()) return error.IvrsAddress;
    if (desc[0] == 0x40) plan.unit.flags &= 0xfe;
    const start: usize = if (desc[0] == 0x10) 24 else 40;
    try plan.devices(desc[start..]);
    if (!plan.supported or plan.unit.ioapic == no_source) return .{};
    plan.unit.exclude(&plan.blocked);
    plan.unit.ports = plan.unit.sources;
    return plan.unit;
}
