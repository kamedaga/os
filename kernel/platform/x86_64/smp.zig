const limine = @import("limine");
const acpi = @import("../acpi.zig");
const map = @import("../map.zig");
const cpu = @import("cpu.zig");
const fault = @import("../panic.zig");
const log = @import("../log.zig");
const probe = @import("boot_options").probe;

const Info = extern struct {
    uid: u32,
    lapic: u32,
    reserved: u64,
    entry: usize,
    argument: usize,
};
const Response = extern struct {
    revision: u64,
    flags: u32,
    bsp: u32,
    count: u64,
    cpus: [*]?*Info,
};
const Request = extern struct {
    id: [4]u64 = limine.requestId(0x95a67b819a1b857e, 0xa0b61b723b6a73e0),
    revision: u64 = 0,
    response: ?*Response = null,
    flags: u64 = 0,
};
export var mp: Request align(8) linksection(".limine_requests") = .{};
export var rsdp: limine.RsdpRequest align(8) linksection(".limine_requests") = .{};
pub var topology: acpi.Topology = undefined;
pub var count: u32 = 1;
var targets: [acpi.max_cpus]?*Info = @splat(null);
pub export var lapic_ids: [acpi.max_cpus]u8 = undefined;
export var ap_root: u64 = 0;
extern fn ap_entry() void;
extern fn ap_online(index: u32, xmask: u32) noreturn;

pub fn discover(offset: u64, ranges: []const map.Entry) !void {
    const info = @as(*volatile limine.RsdpRequest, &rsdp).*.response orelse return error.MissingRsdp;
    const tables = acpi.Tables{ .offset = offset, .ranges = ranges };
    topology = try tables.parse(info.address);
    const processors = @as(*volatile Request, &mp).*.response orelse return error.MissingProcessors;
    if (processors.flags != 0 or processors.count != topology.count or processors.bsp >= acpi.max_cpus)
        return error.ProcessorMismatch;
    // ブートローダーの列挙順に依存せず、必ずBSPをCPU 0にする。
    var seen = [_]bool{false} ** acpi.max_cpus;
    var next: usize = 1;
    for (processors.cpus[0..processors.count]) |maybe| {
        const p = maybe orelse return error.MissingProcessor;
        if (p.lapic >= acpi.max_cpus or !topology.enabled[p.lapic] or seen[p.lapic] or p.entry != 0)
            return error.ProcessorMismatch;
        seen[p.lapic] = true;
        const index = if (p.lapic == processors.bsp) 0 else next;
        if (index >= processors.count) return error.MissingBsp;
        if (index != 0) next += 1;
        lapic_ids[index] = @intCast(p.lapic);
        targets[index] = p;
    }
    if (!seen[processors.bsp]) return error.MissingBsp;
    if (!probe) count = @intCast(processors.count);
    log.write(.boot, "ACPI: MADT reports {d} CPU{s} and {d} I/O APIC{s}", .{
        topology.count,       if (topology.count == 1) "" else "s",
        topology.controllers, if (topology.controllers == 1) "" else "s",
    });
}

// Limine MPのpark中のCPUを解放する。旧HHDMが有効なうちに全ての入口を公開し、
// APは引数を読んだ後にCR3を切り替える。以降はローダー領域を参照しない。
pub fn launch(root: u64) void {
    comptime {
        if (@offsetOf(Info, "argument") != 24) @compileError("Unexpected Limine MP argument offset");
    }
    ap_root = root;
    for (1..count) |index| {
        const p = targets[index].?;
        p.argument = index;
        @atomicStore(usize, &p.entry, @intFromPtr(&ap_entry), .release);
    }
    @memset(&targets, null);
    mp.response = null;
    rsdp.response = null;
}

export fn ap_main(index: u32) noreturn {
    _ = cpu.init(index);
    if (cpu.currentRoot() != ap_root) fault.stop("AP CR3 mismatch");
    ap_online(index, cpu.enableUser());
}
