const std = @import("std");
const fault = @import("../panic.zig");

// 64ビットTSSの非整列フィールドをバイト列に置く。末尾より先をI/Oビットマップ
// の開始位置にして、ユーザーからのポートアクセスを許可しない。
const max_cpus = @import("../acpi.zig").max_cpus;
const Descriptors = struct {
    tss: [104]u8 align(16),
    gdt: [7]u64 align(16),
};
// LTRはGDTのTSS記述子にbusyを書き込むので、同一の表をAPと共有できない。
var tables: [max_cpus]Descriptors align(64) = undefined;
pub export var kernel_stacks: [max_cpus]usize = undefined;

pub fn stackBase(index: usize) usize {
    return @import("../map.zig").stacks + index * 0x40000;
}

pub fn stackTop(index: usize) usize {
    return if (index == 0) @intFromPtr(&boot_stack_top) else stackBase(index) + 17 * 4096;
}

pub fn istTop(index: usize, number: usize) usize {
    return if (index == 0) @intFromPtr(&stacks[number]) + stacks[number].len else stackBase(index) + (22 + number * 5) * 4096;
}

const Gate = extern struct {
    low: u16,
    selector: u16 = 8,
    ist: u8,
    attributes: u8 = 0x8e,
    middle: u16,
    high: u32,
    reserved: u32 = 0,
};
var idt: [256]Gate align(16) = undefined;
const Table = extern struct { limit: u16, address: u64 align(1) };

// 二重障害、NMI、機械検査では元のスタックを信用できない。別々のISTを用意する。
var stacks: [4][16384]u8 align(4096) = undefined;
extern const boot_stack_top: u8;
extern const trap_stubs: [4096]u8;
extern fn load_tables(*const Table, *const Table) void;

pub fn onDebugStack(address: usize) bool {
    const base = @intFromPtr(&stacks[3]);
    return address >= base and address < base + stacks[3].len;
}

fn descriptors(index: usize) void {
    const tss = &tables[index].tss;
    const gdt = &tables[index].gdt;
    tss.* = @splat(0);
    gdt.* = .{ 0, 0x00af9a000000ffff, 0x00cf92000000ffff, 0x00cff2000000ffff, 0x00affa000000ffff, 0, 0 };
    comptime {
        if (@sizeOf(Gate) != 16 or @sizeOf(Table) != 10) @compileError("Invalid descriptor layout");
    }
    std.mem.writeInt(u64, tss[4..12], stackTop(index), .little);
    inline for (0..4) |i| {
        const start = 36 + i * 8;
        std.mem.writeInt(u64, tss[start..][0..8], istTop(index, i), .little);
    }
    std.mem.writeInt(u16, tss[102..], tss.len, .little);
    const base = @intFromPtr(tss);
    gdt[5] = (tss.len - 1) | ((base & 0xffffff) << 16) | (@as(u64, 0x89) << 40) |
        ((base & 0xff000000) << 32);
    gdt[6] = base >> 32;
    if (index == 0) for (&idt, 0..) |*gate, vector| {
        const addr = @intFromPtr(&trap_stubs) + vector * 16;
        gate.* = .{
            // INT3はRing 3のデバッガも使う。DPL 0では#BPの代わりに#GPが発生する。
            .attributes = if (vector == 3) 0xee else 0x8e,
            .low = @truncate(addr),
            .middle = @truncate(addr >> 16),
            .high = @truncate(addr >> 32),
            .ist = switch (vector) {
                8 => 1,
                2 => 2,
                18 => 3,
                3 => 4,
                else => 0,
            },
        };
    };
    load_tables(&.{ .limit = @sizeOf(@TypeOf(gdt.*)) - 1, .address = @intFromPtr(gdt) }, &.{ .limit = @sizeOf(@TypeOf(idt)) - 1, .address = @intFromPtr(&idt) });
    const tr = asm volatile ("str %[tr]"
        : [tr] "=r" (-> u16),
    );
    if (tr != 40) fault.stop("TSS load failed");
}

const Features = struct { a: u32, b: u32, c: u32, d: u32 };

fn cpuid(leaf: u32) Features {
    var a: u32 = undefined;
    var b: u32 = undefined;
    var c: u32 = undefined;
    var d: u32 = undefined;

    asm volatile ("cpuid"
        : [a] "={eax}" (a),
          [b] "={ebx}" (b),
          [c] "={ecx}" (c),
          [d] "={edx}" (d),
        : [leaf] "{eax}" (leaf),
          [sub] "{ecx}" (@as(u32, 0)),
    );
    return .{ .a = a, .b = b, .c = c, .d = d };
}

fn randomWord(comptime instruction: []const u8) ?u64 {
    for (0..10) |_| {
        var word: u64 = undefined;
        var ok: u8 = undefined;
        asm volatile (instruction ++ " %[word]; setc %[ok]"
            : [word] "=&r" (word),
              [ok] "=r" (ok),
            :
            : .{ .cc = true });
        if (ok != 0) return word;
        std.atomic.spinLoopHint();
    }
    return null;
}

// io.hのio_vecと共有する。出力先は呼出し中だけ固定され、ユーザーの入力値は含まない。
const Vector = extern struct { data: [*]u8, size: usize };

export fn random_fill(vectors: [*]const Vector, count: c_uint) bool {
    const has_seed = cpuid(0).a >= 7 and cpuid(7).b & (1 << 18) != 0;
    const has_rand = cpuid(1).c & (1 << 30) != 0;
    const Generator = std.Random.DefaultCsprng;
    var seed: [Generator.secret_seed_length / 8]u64 = undefined;
    defer std.crypto.secureZero(u64, &seed);
    // CPU間で生成状態を共有しない。CFが立たない値や時刻で不足分を補わず、
    // 全語が揃うまで固定したユーザーページには触れない。
    for (&seed) |*word| {
        var entropy = if (has_seed) randomWord("rdseed") else null;
        if (entropy == null and has_rand) entropy = randomWord("rdrand");
        word.* = entropy orelse return false;
    }
    if (std.mem.allEqual(u64, &seed, seed[0])) return false;
    var generator = Generator.init(@bitCast(seed));
    defer std.crypto.secureZero(u8, std.mem.asBytes(&generator));
    for (vectors[0..count]) |v| generator.fill(v.data[0..v.size]);
    return true;
}

pub fn tscHz() u64 {
    // 水晶の周波数を返さないCPUでは機種名やコア周波数から推定しない。
    if (cpuid(0).a < 0x15) return 0;
    const ratio = cpuid(0x15);
    if (ratio.a == 0 or ratio.b == 0 or ratio.c == 0) return 0;
    return @as(u64, ratio.c) * ratio.b / ratio.a;
}

// GSの設定やAPICの写像に失敗した場合も、停止したCPUを識別できるようにする。
pub fn initialApicId() u8 {
    return @intCast(cpuid(1).b >> 24);
}

pub fn readMsr(number: u32) u64 {
    var lo: u32 = undefined;
    var hi: u32 = undefined;
    asm volatile ("rdmsr"
        : [lo] "={eax}" (lo),
          [hi] "={edx}" (hi),
        : [number] "{ecx}" (number),
    );
    return (@as(u64, hi) << 32) | lo;
}

pub fn writeMsr(number: u32, value: u64) void {
    asm volatile ("wrmsr"
        :
        : [number] "{ecx}" (number),
          [lo] "{eax}" (@as(u32, @truncate(value))),
          [hi] "{edx}" (@as(u32, @truncate(value >> 32))),
        : .{ .memory = true });
}

// BSPがAP起動前に確定する。移動後もユーザーが同じ命令を使えることを保証する。
var fsgsbase: bool = false;
export var pku_enabled: bool = false;

pub fn init(index: usize) u64 {
    descriptors(index);
    const cr4 = asm volatile ("mov %%cr4, %[out]"
        : [out] "=r" (-> u64),
    );
    if (cr4 & (1 << 12) != 0) fault.stop("Five-level paging is unsupported");
    // APICの検出と時計の校正は、ユーザー実行の準備より前にこれらを使う。
    const required = (1 << 4) | (1 << 5) | (1 << 9) | (1 << 16);
    if (cpuid(1).d & required != required) fault.stop("TSC, MSR, APIC and PAT required");
    if (cpuid(0x80000000).a < 0x80000008) fault.stop("Missing address width support");
    const extended = cpuid(0x80000001).d;
    if (extended & (1 << 20) == 0) fault.stop("NX is required");
    if (extended & (1 << 11) == 0) fault.stop("SYSCALL is required");
    const supported = cpuid(0).a >= 7 and cpuid(7).b & 1 != 0;
    if (index == 0) fsgsbase = supported;
    if (supported != fsgsbase) fault.stop("FSGSBASE mismatch");
    const pku = cpuid(0).a >= 7 and cpuid(7).c & (1 << 3) != 0;
    if (index == 0) pku_enabled = pku;
    if (pku != pku_enabled) fault.stop("PKU mismatch");
    const bits = cpuid(0x80000008).a & 0xff;
    if (bits < 32 or bits > 52) fault.stop("Invalid physical address width");

    // 復帰経路が用意されるまではSYSCALLを無効にする。予約ビットを変更しない。
    const efer = 0xc0000080;
    writeMsr(efer, (readMsr(efer) | (1 << 11)) & ~@as(u64, 1));
    writeMsr(0xc0000100, 0);
    writeMsr(0xc0000101, 0);
    writeMsr(0xc0000102, 0);
    const cr0 = asm volatile ("mov %%cr0, %[out]"
        : [out] "=r" (-> u64),
    );
    asm volatile ("mov %[in], %%cr0"
        :
        : [in] "r" (cr0 | (1 << 16)),
        : .{ .memory = true });
    // 旧Global変換を持ち越さず、Phase 2のTLB処理が前提とするPCID 0を使う。
    var flags = cr4 & ~@as(u64, (1 << 7) | (1 << 17));
    if (cpuid(0).a >= 7 and cpuid(7).b & (1 << 7) != 0) flags |= 1 << 20;
    asm volatile ("mov %[in], %%cr4"
        :
        : [in] "r" (flags),
        : .{ .memory = true });
    return @as(u64, 1) << @intCast(bits);
}

pub fn activate(root: u64) void {
    asm volatile ("mov %[in], %%cr3"
        :
        : [in] "r" (root),
        : .{ .memory = true });
    if (currentRoot() != root) fault.stop("CR3 switch failed");
}

pub fn currentRoot() u64 {
    return asm volatile ("mov %%cr3, %[out]"
        : [out] "=r" (-> u64),
    );
}

extern fn syscall_entry() void;

pub fn enableUser() u32 {
    const features = cpuid(1);
    const required = (1 << 24) | (1 << 25) | (1 << 26);
    if (features.d & required != required) fault.stop("FXSR and SSE2 required");
    const cr0 = asm volatile ("mov %%cr0, %[out]"
        : [out] "=r" (-> u64),
    );
    asm volatile ("mov %[in], %%cr0"
        :
        : [in] "r" ((cr0 & ~@as(u64, 12)) | 2),
        : .{ .memory = true });
    const cr4 = asm volatile ("mov %%cr4, %[out]"
        : [out] "=r" (-> u64),
    );
    // 有効化する拡張状態を保存領域に収まるx87・SSE・AVXに限定する。
    const xsave = features.c & (1 << 26) != 0;
    // ユーザー側のCPUID判定と命令の可否を全CPUで一致させる。
    var flags = (cr4 | 0x600) & ~@as(u64, (1 << 16) | (1 << 18) | (1 << 22));
    // PKRU は Thread ごとに別途退避する。XRSTOR で変更させないため XCR0[9] は立てない。
    if (pku_enabled) flags |= 1 << 22;
    if (fsgsbase) flags |= 1 << 16;
    if (xsave) flags |= 1 << 18;
    asm volatile ("mov %[in], %%cr4"
        :
        : [in] "r" (flags),
        : .{ .memory = true });
    var mask: u32 = 0;
    if (xsave) {
        mask = if (features.c & (1 << 28) != 0 and cpuid(13).a & 4 != 0) 7 else 3;
        asm volatile ("xsetbv"
            :
            : [index] "{ecx}" (@as(u32, 0)),
              [lo] "{eax}" (mask),
              [hi] "{edx}" (@as(u32, 0)),
            : .{ .memory = true });
        if (cpuid(13).b > 832) fault.stop("XState area too small");
    }
    // STARのカーネルCS=8、SS=16。入口とフラグマスクの登録後にのみSCEを立てる。
    writeMsr(0xc0000081, (@as(u64, 16) << 48) | (8 << 32));
    writeMsr(0xc0000082, @intFromPtr(&syscall_entry));
    writeMsr(0xc0000084, 0xffffffff);
    writeMsr(0xc0000080, readMsr(0xc0000080) | 1);
    return mask;
}

fn readFsBase() u64 {
    if (!fsgsbase) return readMsr(0xc0000100);
    return asm volatile ("rdfsbase %[fs]"
        : [fs] "=r" (-> u64),
    );
}

export fn user_bases(bases: *[2]u64, save: bool) void {
    // SYSCALL・ユーザーIRQのSWAPGS後はGS_BASEがCPU固有領域を指す。
    // ユーザー側のGSは交換相手のMSRから読む。ここでGSを再ロードしてはならない。
    if (save) {
        bases.* = .{ readFsBase(), readMsr(0xc0000102) };
    } else {
        // 移動先CPUの実値を照合する。ユーザーがFS選択子を変更していた場合は
        // 同じ基底でも選択子を消し、その操作で変わり得る基底を再設定する。
        const fs = asm volatile ("mov %%fs, %[out]"
            : [out] "=r" (-> u16),
        );
        if (fs != 0) {
            asm volatile ("mov %%ax, %%fs"
                :
                : [zero] "{ax}" (@as(u16, 0)),
                : .{ .memory = true });
        }
        if (fsgsbase) {
            asm volatile ("wrfsbase %[base]"
                :
                : [base] "r" (bases[0]),
                : .{ .memory = true });
        } else if (fs != 0 or readFsBase() != bases[0]) {
            writeMsr(0xc0000100, bases[0]);
        }
        if (readMsr(0xc0000102) != bases[1]) writeMsr(0xc0000102, bases[1]);
    }
}
