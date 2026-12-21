const std = @import("std");
const limine = @import("limine");
const map = @import("map.zig");
const smp = @import("x86_64/smp.zig");
const cpu = @import("x86_64/cpu.zig");
const log = @import("log.zig");
const options = @import("boot_options");
const page = map.page;
const huge = 2 * 1024 * 1024;
const rw = 2;
const nx = @as(u64, 1) << 63;
const Table = [512]u64;

extern const __kernel_text_start: u8;
extern const __kernel_rodata_start: u8;
extern const __kernel_data_start: u8;
extern const __kernel_image_end: u8;
extern const boot_guard: u8;

// CR3切替後も物理範囲の分類を保持する。旧HHDMを指す応答ポインタは保存しない。
var entries: [1024]map.Entry = undefined;
var count: usize = 0;
var physical_limit: u64 = 0;
// APのスタック領域の上に、経路設定中だけMSI-Xの表を指す窓を一つ取る。
const window = map.stacks + 0x8000000;
var window_pte: *u64 = undefined;
var window_page: u64 = 0;
extern fn x86_invalidate(va: u64) void;

// 編集区間内で設定と解除を対にする。別CPUへ切り替わっても前回の変換を使わない。
export fn pci_page(physical: u64) ?[*]volatile u32 {
    const base = std.mem.alignBackward(u64, physical, page);
    if (base != window_page) {
        @atomicStore(u64, window_pte, if (base == 0) 0 else base | nx | rw | 0x19, .seq_cst);
        x86_invalidate(window);
        window_page = base;
    }
    return if (physical == 0) null else @ptrFromInt(window + physical % page);
}

fn available(device: map.Range, firmware: bool) bool {
    if (device.start < 0x100000 or device.end > physical_limit) return false;
    for (physicalMap()) |entry| {
        if (firmware and entry.kind == 1) continue;
        const range = map.Range{ .start = entry.base, .end = entry.base + entry.length };
        if (range.intersects(device)) return false;
    }
    return true;
}

export fn pci_bar_valid(start: u64, bytes: u64) bool {
    if (bytes == 0 or bytes > std.math.maxInt(u64) - start) return false;
    const r = map.Range{ .start = start, .end = start + bytes };
    const t = &smp.topology;
    // 予約済み物理範囲に割込みコントローラや設定空間が含まれている場合もある。
    if (!available(r, false) or r.intersects(.{ .start = 0xfec00000, .end = 0x100000000 })) return false;
    if (r.intersects(.{ .start = t.lapic, .end = t.lapic + page })) return false;
    for (t.io[0..t.controllers]) |io| {
        if (r.intersects(.{ .start = io.address, .end = @as(u64, io.address) + page })) return false;
    }
    for (t.windows[0..t.window_count]) |w| if (r.intersects(w.range())) return false;
    for (t.remappers.active()) |*unit|
        if (r.intersects(.{ .start = unit.address, .end = unit.address + unit.bytes() })) return false;
    return true;
}

pub fn physicalMap() []const map.Entry {
    return entries[0..count];
}

pub var root: u64 = 0;
pub var remap_pages: u64 = 0;
extern fn amd_boot_pages() usize;

const Builder = struct {
    offset: u64,
    pool: map.Range,

    fn table(self: *Builder, physical: u64) *Table {
        return @ptrFromInt(self.offset + physical);
    }

    fn allocate(self: *Builder) !u64 {
        if (self.pool.size() < page) return error.NoPageTables;
        const physical = self.pool.start;
        self.pool.start += page;
        @memset(self.table(physical), 0);
        return physical;
    }

    fn vacant(self: *Builder, va: u64, large: bool) !*u64 {
        var current = self.table(root);
        for ([_]u6{ 39, 30, 21, 12 }) |shift| {
            const slot = &current[(va >> shift) & 511];
            if (shift == 12 or (large and shift == 21)) {
                if (slot.* != 0) return error.DuplicateMapping;
                return slot;
            }
            if (slot.* & 128 != 0) return error.DuplicateMapping;
            if (slot.* == 0) slot.* = (try self.allocate()) | rw | 1;
            current = self.table(slot.* & ~@as(u64, page - 1));
        }
        unreachable;
    }

    fn install(self: *Builder, va: u64, pa: u64, flags: u64, large: bool) !void {
        const slot = try self.vacant(va, large);
        slot.* = pa | flags | 1 | (if (large) @as(u64, 128) else 0);
    }

    fn stack(self: *Builder, top: u64, pages: usize) !void {
        // 直下の一枚を未写像のまま残す。APの起動前に全スタックの寿命を確定する。
        for (1..pages + 1) |i|
            try self.install(top - i * page, try self.allocate(), rw | nx, false);
    }

    fn mmio(self: *Builder, address: u64, bytes: u64) !void {
        if (address >= physical_limit or bytes > physical_limit - address) return error.MmioAddress;
        const device = map.Range{ .start = address, .end = address + bytes };
        if (!available(device, true)) return error.MmioOverlapsRam;
        // x86の標準PATでPCD=PWT=1はUC。ECAMは整列した部分だけ大ページにまとめる。
        try self.linear(device, rw | nx | 0x18);
    }

    fn linear(self: *Builder, r: map.Range, flags: u64) !void {
        var p = r.start;
        while (p < r.end) {
            // 2MiB全体が利用可能な場合だけ大ページを使い、予約領域やMMIOを跨がない。
            const large = p % huge == 0 and r.end - p >= huge;
            try self.install(map.direct + p, p, flags, large);
            p += if (large) @as(u64, huge) else page;
        }
    }
};

pub fn build(response: *const limine.MemmapResponse, loader: u64, address: *const limine.ExecutableAddressResponse, limit: u64, blob: ?map.Range) !map.Range {
    if (response.entry_count == 0 or response.entry_count > entries.len)
        return error.MapSize;
    count = response.entry_count;
    for (entries[0..count], response.entries[0..count]) |*dest, source| {
        // 未知の種別を列挙型へ変換せず予約扱いで保存する。
        const raw: *const map.Entry = @ptrCast(source orelse return error.MissingEntry);
        dest.* = raw.*;
    }
    const start = @intFromPtr(&__kernel_text_start);
    const end = @intFromPtr(&__kernel_image_end);
    if (start != map.image or address.virtual_base != start or address.physical_base % page != 0)
        return error.ImageBase;
    const image = map.Range{
        .start = address.physical_base,
        .end = try std.math.add(u64, address.physical_base, end - start),
    };
    const region = try map.select(entries[0..count], image, limit);
    if (loader < map.direct or loader % page != 0 or region.end > std.math.maxInt(u64) - loader)
        return error.InvalidHhdm;
    log.write(.boot, "Memory map: {d} entries", .{count});
    if (options.smoke or options.probe)
        log.write(.diagnostic, "Memory: boot arena 0x{x:0>16}..0x{x:0>16}", .{ region.start, region.end });

    var builder = Builder{ .offset = loader, .pool = region };
    physical_limit = @min(limit, map.stacks - map.direct);
    root = try builder.allocate();
    // 実行中のコード・スタック・記述子は仮想番地を維持する。カーネル像を
    // 直結写像に含めると読み取り専用コードに書込み可能な別名が生じる。
    var va: u64 = start;
    while (va < end) : (va += page) {
        if (va == @intFromPtr(&boot_guard)) continue;
        const flags: u64 = if (va < @intFromPtr(&__kernel_rodata_start))
            0
        else if (va < @intFromPtr(&__kernel_data_start))
            nx
        else
            nx | rw;
        try builder.install(va, image.start + (va - start), flags, false);
    }
    for (physicalMap()) |entry| {
        if (map.usable(entry)) |r| try builder.linear(r, rw | nx);
    }
    if (blob) |data| {
        // Limineでは実行像とモジュールは同じ種別。末尾の端数を含む全ページが
        // モジュール専用でなければ、カーネル像への書込み可能な別名が生じる。
        const pages = try map.modulePages(physicalMap(), image, data, physical_limit);
        try builder.linear(pages, rw | nx);
    }
    try smp.discover(loader, physicalMap());
    const t = &smp.topology;
    try builder.mmio(t.lapic, page);
    for (t.io[0..t.controllers]) |io| try builder.mmio(io.address, page);
    for (t.windows[0..t.window_count]) |w| try builder.mmio(w.range().start, w.range().size());
    if (t.remappers.count != 0) {
        // MMIOのページ表確保が連続した起動用領域に割り込まないよう先に全て張る。
        for (t.remappers.active()) |*unit| try builder.mmio(unit.address, unit.bytes());
        // VT-dはルート、割込み表、キュー、要求元表、完了語。AMD-Viは全BDFの
        // デバイス表とキュー、完了語、機能別の割込み表。DMAの変換表はpool作成時に課金する。
        const pages: usize = if (t.remappers.units[0].amd) amd_boot_pages() else 5 * t.remappers.count;
        remap_pages = try builder.allocate();
        for (1..pages) |_| _ = try builder.allocate();
    }
    const slot = try builder.vacant(window, false);
    window_pte = @ptrFromInt(map.direct + (@intFromPtr(slot) - loader));
    for (1..smp.count) |index| {
        try builder.stack(cpu.stackTop(index), 16);
        for (0..4) |i| try builder.stack(cpu.istTop(index, i), 4);
    }
    for (0..smp.count) |index| cpu.kernel_stacks[index] = cpu.stackTop(index);
    smp.launch(root);
    cpu.activate(root);
    return builder.pool;
}
