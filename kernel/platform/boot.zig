const std = @import("std");
const limine = @import("limine");
const serial = @import("serial");
const log = @import("log.zig");
const smp = @import("x86_64/smp.zig");
const cpu = @import("x86_64/cpu.zig");
const memory = @import("boot_memory.zig");
const map = @import("map.zig");
const failure = @import("panic.zig");
const options = @import("boot_options");
const probe = options.probe;

pub const panic = std.debug.FullPanic(failure.zigPanic);
comptime {
    _ = @import("kernel.zig");
    _ = @import("trap.zig");
}

export var requests_start align(8) linksection(".limine_requests_start") = limine.requests_start_marker;
export var revision align(8) linksection(".limine_requests") = [3]u64{
    limine.base_revision_magic0, limine.base_revision_magic1, 4,
};
export var hhdm: limine.HhdmRequest align(8) linksection(".limine_requests") = .{};
export var memmap: limine.MemmapRequest align(8) linksection(".limine_requests") = .{};
export var executable: limine.ExecutableAddressRequest align(8) linksection(".limine_requests") = .{};
export var modules: limine.ModuleRequest align(8) linksection(".limine_requests") = .{
    .internal_module_count = 0,
    .internal_modules = null,
};
export var requests_end align(8) linksection(".limine_requests_end") = limine.requests_end_marker;

export fn platform_power(action: c_uint) c_int {
    return @import("power.zig").execute(action);
}

export fn console_try(byte: u8) bool {
    return serial.tryByte(byte);
}

// ローダーのHHDMはCR3切替で消える。応答のポインタは持ち越さず物理範囲だけを残す。
fn initialModule(loader: u64) !?map.Range {
    const response = @as(*volatile limine.ModuleRequest, &modules).*.response orelse return null;
    if (response.module_count == 0) return null;
    if (response.module_count != 1) return error.MultipleBootModules;
    const file = response.modules[0] orelse return error.MissingBootModule;
    const address = @intFromPtr(file.address orelse return error.MissingBootModule);
    if (address < loader or file.size == 0) return error.InvalidBootModule;
    const base = address - loader;
    return .{ .start = base, .end = try std.math.add(u64, base, file.size) };
}

extern fn boot_core(usize, u64, u64, *const [512]u64, u32) c_int;
extern fn boot_add_ram(usize, u64, u64) c_int;
extern fn boot_free_pages() u64;
extern fn probe_vm(u64) c_int;
extern const __kernel_rodata_start: u8;

export fn kernel_main() callconv(.c) noreturn {
    serial.init();
    // ローダーが最終行を閉じずに制御を渡しても、バナーは行頭から始める。
    serial.write("\n");
    log.write(.banner, "Welcome to the PachaOS Microkernel!", .{});
    const limit = cpu.init(0);
    log.write(.boot, "CPU0: x86-64, GDT, IDT and TSS loaded, NX and WP enabled", .{});
    // 応答はローダーがELF読込み後に書く。コンパイル時の初期値を使わせない。
    if (@as(*volatile u64, &revision[2]).* != 0) failure.stop("Unsupported Limine base revision");
    const info = @as(*volatile limine.MemmapRequest, &memmap).*.response orelse failure.stop("Missing memory map");
    const offset = @as(*volatile limine.HhdmRequest, &hhdm).*.response orelse failure.stop("Missing HHDM");
    const address = @as(*volatile limine.ExecutableAddressRequest, &executable).*.response orelse failure.stop("Missing kernel address");
    const blob = initialModule(offset.offset) catch |err| failure.stop(@errorName(err));
    modules.response = null;
    const ram = memory.build(info, offset.offset, address, limit, blob) catch |err| failure.stop(@errorName(err));
    // 旧ローダーの直結写像は消えている。応答の再参照を防ぐため要求側も切り離す。
    memmap.response = null;
    executable.response = null;
    hhdm.response = null;
    failure.setStage(.MemoryReady);
    if (probe or options.smoke)
        log.write(.diagnostic, "Kernel CR3=0x{x:0>16}", .{cpu.currentRoot()});
    const status = boot_core(map.direct, ram.start, ram.end, @ptrFromInt(map.direct + memory.root), smp.count);
    if (status != 0) {
        log.write(.diagnostic, "Core initialization returned {d}", .{status});
        failure.stop("Core initialization failed");
    }
    for (memory.physicalMap()) |entry| {
        const r = map.usable(entry) orelse continue;
        // 初期表は最大領域の先頭から消費済み。終端は変わらず、他の領域と重ならない。
        if (r.end == ram.end) continue;
        if (boot_add_ram(map.direct, r.start, r.end) != 0) failure.stop("RAM registration failed");
    }
    failure.setStage(.CoreReady);
    log.write(.boot, "Memory: {d} free pages", .{boot_free_pages()});

    const t = &smp.topology;
    // 例外試験用の像では最終代替のPIT較正とIRQ0の配線も実際に通す。
    const source = bsp_hardware(map.direct, t.lapic, if (probe) 0 else cpu.tscHz(), if (probe) 0 else t.pm_timer);
    log.write(.boot, "Clock: TSC frequency from {s}", .{std.mem.span(source)});
    const pit = t.route(0);
    const flags: u32 = (if (pit.low) @as(u32, 1 << 13) else 0) | (if (pit.level) @as(u32, 1 << 15) else 0);
    for (t.io[0..t.controllers]) |io|
        apic_route(map.direct + @as(u64, io.address), io.first, pit.gsi, flags, io.id);
    if (probe) {
        // 例外試験ではBSPだけが参加し、初期Taskを作らずに割込みを有効にする。
        failure.setStage(.Online);
        pit_verify();
        log.write(.diagnostic, "IOAPIC: PIT interrupt delivered", .{});
        asm volatile ("int3");
        if (probe_vm(memory.root) != 0) failure.stop("VM probe failed");
        log.write(.diagnostic, "Page fault recovered and VM released", .{});
        // 読取り専用領域への書込みは回復してはいけない。実際の保護違反を発生させる。
        asm volatile ("movb $0, (%[ptr])"
            :
            : [ptr] "r" (&__kernel_rodata_start),
            : .{ .memory = true });
        failure.stop("Write protection missing");
    }
    const plans = &t.remappers;
    const devices = pci_init(map.direct, &t.windows, @intCast(t.window_count), &plans.units, @intCast(plans.count), memory.remap_pages);
    if (devices < 0) failure.stop("PCI initialization failed");
    if (t.keyboard) install_keyboard();
    const dma = dma_available();
    const remapped = remap_ready() or (dma and plans.units[0].amd);
    log.write(.boot, "PCI: {d} function{s}, {d} ECAM window{s}, {s}", .{
        devices,
        if (devices == 1) "" else "s",
        t.window_count,
        if (t.window_count == 1) "" else "s",
        if (remapped) "interrupt remapping enabled" else "legacy interrupts",
    });
    if (dma) log.write(.boot, "IOMMU: DMA isolation enabled ({s})", .{if (plans.units[0].amd) "AMD-Vi" else "VT-d"});
    const image = @embedFile("initial");
    const mask = cpu.enableUser();
    log.write(.boot, "FPU: using {s} for user state", .{if (mask != 0) "XSAVE" else "FXSAVE"});
    const data: ?[*]const u8 = if (blob) |r| @ptrFromInt(map.direct + r.start) else null;
    user_start(memory.root, mask, image, image.len, data, if (blob) |r| r.size() else 0);
}

extern fn bsp_hardware(direct: usize, lapic: u64, tsc_hz: u64, pm_timer: u16) [*:0]const u8;
extern fn apic_route(address: usize, first: u32, gsi: u32, flags: u32, controller: u8) void;
extern fn install_keyboard() void;
extern fn pit_verify() void;
const acpi = @import("acpi.zig");
extern fn pci_init(usize, [*]const acpi.Window, u32, [*]const acpi.Remapper, u32, u64) c_int;
export fn pci_root_gsi(id: u64, pin: u8, q35: bool) u8 {
    return smp.topology.pciGsi(id, pin, q35);
}
export fn dmar_io_source(address: u64, controller: u8) u32 {
    return smp.topology.ioSource(address, controller);
}
export fn pci_covered(plan: *const acpi.Remapper, id: u16, bridge: bool) bool {
    return if (bridge) plan.coversPort(id) else plan.covers(id);
}
extern fn dma_available() bool;
extern fn remap_ready() bool;
extern fn user_start(u64, u32, [*]const u8, usize, ?[*]const u8, usize) noreturn;

// 初期Memoryへのコピーが済むまで元の領域をアロケータに渡さない。
// 管理情報に使われたページを除く実際の増加分を終了時の回収検査に使う。
export fn release_boot_module(data: [*]const u8, bytes: usize) void {
    const base = @intFromPtr(data) - map.direct;
    const before = boot_free_pages();
    const end = std.mem.alignForward(u64, base + bytes, map.page);
    if (boot_add_ram(map.direct, base, end) != 0) failure.stop("Module reclamation failed");
    log.write(.boot, "Module: {d} bytes, reclaimed {d} pages", .{ bytes, boot_free_pages() - before });
}

export fn dma_report(requester: u64, operation: u64, reason: [*:0]const u8) void {
    log.write(.diagnostic, "IOMMU: DMA held requester=0x{x:0>16} operation={d} reason={s}", .{
        requester, operation, std.mem.span(reason),
    });
}

export fn user_result(id: u64, result: c_int) void {
    if (options.smoke or result != 0)
        log.write(.diagnostic, "Thread {d} exited result={d}", .{ id, result });
}

export fn user_stop(status: c_int) noreturn {
    if (status != 0) {
        log.write(.diagnostic, "User execution stopped status={d} apic={d} caller=0x{x:0>16}", .{
            status, cpu.initialApicId(), @returnAddress(),
        });
        failure.stop("User execution failed");
    }
    log.write(.diagnostic, "User tasks finished, free pages={d}", .{boot_free_pages()});
    failure.halt();
}

export fn smp_ready(count: u32) void {
    failure.setStage(.Online);
    log.write(.boot, "SMP: {d} CPU{s} online", .{ count, if (count == 1) "" else "s" });
    log.write(.boot, "Starting the initial task", .{});
}

export fn smp_report(index: u32, events: u32) void {
    if (options.smoke)
        log.write(.diagnostic, "CPU{d}: events=0x{x:0>16} apic={d}", .{ index, events, smp.lapic_ids[index] });
}
