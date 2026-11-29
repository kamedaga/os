//! Native non-PCI resource ownership. This module performs no keyboard
//! protocol, decoding, controller reset, or driver timeout policy.
const std = @import("std");
const abi = @import("kernel_abi_root").capsule_abi;
const power = @import("acpi_power.zig");
const acpi = @import("acpi_tables.zig");
const arch = @import("arch/x86_64/platform.zig");
const smp = @import("smp.zig");
const lapic = @import("lapic.zig");
const mmio = @import("memory/mmio.zig");

// 0x40=timer, 0x41=unrouted device, 0x42=scheduler/maintenance IPI.
pub const interrupt_vector: u8 = 0x43;
pub const sci_vector: u8 = 0x44;
pub const gpio_vector: u8 = 0x45;
pub const ResourceId = enum(u64) { i8042 = abi.platform_device_i8042, acpi_ec = abi.platform_device_acpi_ec, gpio = abi.platform_device_gpio };
pub const Grant = struct { resource: ResourceId = .i8042, generation: u64 = 0 };
pub const Descriptor = extern struct {
    resource_id: u64 = @intFromEnum(ResourceId.i8042),
    kind: u64 = abi.platform_device_i8042,
    data_port: u64 = 0x60,
    command_port: u64 = 0x64,
    irq: u64 = 1,
    gsi: u64 = 1,
    irq_flags: u64 = 0,
    flags: u64 = abi.platform_flag_fadt_8042 | abi.platform_flag_controller_write,
};
pub const IrqGrant = struct { device: Grant, epoch: u64 };

const Route = struct { gsi: u32 = 1, flags: u64 = 0 };
const Controller = struct { base: u32, gsi_base: u32, id: u8 };
const Geometry = struct { end: u32, last_pin: u8 };
fn legacyDestination(id: u32) ?u8 {
    return if (id <= 255) @intCast(id) else null;
}
fn controllerGeometry(ctl: Controller, version: u32, id_register: u32) !Geometry {
    const last_pin = (version >> 16) & 255;
    // IOREGSEL is 8 bits: pin 119 ends at high selector 0xff. Never wrap a
    // firmware/controller pin count into another register or truncate APIC ID.
    if (version == 0xffffffff or last_pin > 119 or ((id_register >> 24) & 15) != ctl.id) return error.Invalid;
    return .{ .end = std.math.add(u32, ctl.gsi_base, last_pin + 1) catch return error.Invalid, .last_pin = @intCast(last_pin) };
}

fn read32(bytes: []const u8, offset: usize) u32 {
    return std.mem.readInt(u32, bytes[offset..][0..4], .little);
}

fn checkedTable(bytes: []const u8, signature: *const [4]u8, minimum: usize) bool {
    if (bytes.len < minimum or !std.mem.eql(u8, bytes[0..4], signature) or read32(bytes, 4) != bytes.len) return false;
    var sum: u8 = 0;
    for (bytes) |byte| sum +%= byte;
    return sum == 0;
}

pub fn has8042(fadt: []const u8) bool {
    // IA-PC_BOOT_ARCH was reserved before FADT revision 3. A set bit in an
    // older reserved field cannot confer access to the reset-capable port.
    return checkedTable(fadt, "FACP", 111) and fadt[8] >= 3 and
        (std.mem.readInt(u16, fadt[109..111], .little) & 2) != 0;
}

const Entries = struct {
    bytes: []const u8,
    offset: usize = 44,
    fn next(self: *Entries) !?[]const u8 {
        if (self.offset == self.bytes.len) return null;
        if (self.offset > self.bytes.len or self.bytes.len - self.offset < 2) return error.Invalid;
        const len = self.bytes[self.offset + 1];
        if (len < 2 or len > self.bytes.len - self.offset) return error.Invalid;
        const entry = self.bytes[self.offset..][0..len];
        self.offset += len;
        return entry;
    }
};

fn controller(entry: []const u8) !Controller {
    if (entry.len != 12 or entry[3] != 0) return error.Invalid;
    const base = read32(entry, 4);
    if (base < 0x100000 or base & 4095 != 0) return error.Invalid;
    return .{ .base = base, .gsi_base = read32(entry, 8), .id = entry[2] };
}

pub fn keyboardRoute(madt: []const u8) !Route {
    return isaRoute(madt, 1, 0);
}
fn isaRoute(madt: []const u8, source_irq: u4, defaults: u64) !Route {
    if (!checkedTable(madt, "APIC", 44)) return error.Invalid;
    var routes: [16]Route = undefined;
    var overrides: u16 = 0;
    for (&routes, 0..) |*route, i| route.* = .{ .gsi = @intCast(i), .flags = if (i == source_irq) defaults else 0 };
    var entries = Entries{ .bytes = madt };
    while (try entries.next()) |entry| {
        switch (entry[0]) {
            1 => {
                _ = try controller(entry);
            },
            2 => {
                if (entry.len != 10 or entry[2] != 0 or entry[3] >= 16) return error.Invalid;
                const source: u4 = @intCast(entry[3]);
                if (overrides & (@as(u16, 1) << source) != 0) return error.Invalid;
                overrides |= @as(u16, 1) << source;
                const flags = std.mem.readInt(u16, entry[8..10], .little);
                const polarity = flags & 3;
                const trigger = (flags >> 2) & 3;
                if (flags & ~@as(u16, 15) != 0 or polarity == 2 or trigger == 2) return error.Invalid;
                const prior = routes[source].flags;
                routes[source] = .{ .gsi = read32(entry, 4), .flags = (if (polarity == 3 or (polarity == 0 and prior & abi.platform_irq_active_low != 0)) abi.platform_irq_active_low else @as(u64, 0)) |
                    (if (trigger == 3 or (trigger == 0 and prior & abi.platform_irq_level != 0)) abi.platform_irq_level else @as(u64, 0)) };
            },
            else => {},
        }
    }
    // A dedicated capability cannot own a shared ISA pin: neither mask nor
    // retirement may affect an unrelated device on that pin.
    for (routes, 0..) |route, i| if (i != source_irq and route.gsi == routes[source_irq].gsi) return error.Invalid;
    entries = .{ .bytes = madt };
    while (try entries.next()) |entry| {
        if (entry[0] == 3 and (entry.len != 8 or read32(entry, 4) == routes[source_irq].gsi)) return error.Invalid;
    }
    return routes[source_irq];
}

/// K serializes ownership, PIO and IOREGSEL/window transactions. The interrupt
/// path never acquires K. SCI mask-before-EOI also takes the selector lock. Drain runs without a leaf/VM lock and may service IPIs.
const Ownership = struct {
    resource: ResourceId = .i8042,
    generation: u64 = 0,
    references: u32 = 0,
    next_epoch: u64 = 0,
    active_epoch: u64 = 0,
    poisoned: bool = false,

    fn valid(self: *const Ownership, grant: Grant) bool {
        return grant.resource == self.resource and grant.generation != 0 and
            grant.generation == self.generation and self.references != 0 and !self.poisoned;
    }
    fn claim(self: *Ownership) ?Grant {
        if (self.poisoned or self.references != 0 or self.generation == std.math.maxInt(u64)) return null;
        self.generation += 1;
        self.references = 1;
        return .{ .resource = self.resource, .generation = self.generation };
    }
    fn release(self: *Ownership, grant: Grant) void {
        // Poisoned ownership still has to discharge its references; poison
        // blocks reuse rather than leaking object storage or granting a lease.
        if (grant.resource != self.resource or grant.generation != self.generation or self.references == 0) return;
        self.references -= 1;
    }
    fn irqValid(self: *const Ownership, irq: IrqGrant) bool {
        return self.valid(irq.device) and irq.epoch != 0 and irq.epoch == @atomicLoad(u64, &self.active_epoch, .acquire);
    }
    fn acquireIrq(self: *Ownership, grant: Grant, io: anytype) ?IrqGrant {
        if (!self.valid(grant) or self.active_epoch != 0 or self.references == std.math.maxInt(u32) or self.next_epoch == std.math.maxInt(u64)) return null;
        if (!io.maskAndDrain()) {
            self.poisoned = true;
            return null;
        }
        self.next_epoch += 1;
        self.references += 1;
        @atomicStore(u64, &self.active_epoch, self.next_epoch, .release);
        return .{ .device = grant, .epoch = self.next_epoch };
    }
    fn retire(self: *Ownership, irq: IrqGrant, io: anytype) bool {
        if (!self.irqValid(irq) or !io.maskAndDrain()) return false;
        @atomicStore(u64, &self.active_epoch, 0, .release);
        self.release(irq.device);
        return true;
    }
};

const InitPhase = enum { firmware_evidence, madt, boot_uc_mapping, prepared, interrupt_remapping, destination, controller_geometry, firmware_route, firmware_drain, native_route, ready };
const Hardware = struct {
    vector: u8 = interrupt_vector,
    registers: ?mmio.Borrow = null,
    descriptor: Descriptor = .{},
    pin: u8 = 0,
    destination: u8 = 0,
    ready: bool = false,
    rte_touched: bool = false,
    phase: InitPhase = .firmware_evidence,
};

const pci = @import("pci.zig");
const WiredLine = struct {
    hw: Hardware = .{},
    device: u64 = 0,
    reserved_gsi: ?u32 = null,
    count: u64 = 0,
    leased: bool = false,
    poisoned: bool = false,
};

const State = struct {
    selector_lock: u8 = 0,
    wired: [pci.interrupt_device_count]WiredLine = [_]WiredLine{.{}} ** pci.interrupt_device_count,
    wired_madt: ?[]const u8 = null,
    reserved_sci: ?u32 = null,
    gpio_owner: Ownership = .{ .resource = .gpio },
    gpio: Hardware = .{ .vector = gpio_vector, .descriptor = .{ .resource_id = abi.platform_device_gpio, .kind = abi.platform_device_gpio, .flags = 0, .command_port = 0, .data_port = 0, .irq = 0, .gsi = 0 } },
    gpio_present: bool = false,
    sci_count: u64 = 0,
    gpio_count: u64 = 0,
    gpio_gsi: ?u32 = null,
    mode: ?power.ModeRegisters = null,
    mode_requested: bool = false,
    ec: ?struct { descriptor: Descriptor, gpe: power.GpeLine } = null,
    ec_owner: Ownership = .{ .resource = .acpi_ec },
    sci: Hardware = .{ .vector = sci_vector },
    keyboard: Hardware = .{},
    prepared_madt: ?[]const u8 = null,
    has_keyboard: bool = false,
    ownership: Ownership = .{},
    test_io: if (@import("builtin").is_test) struct { masked: bool = true, drain_ok: bool = true, operations: usize = 0, last_write: u8 = 0 } else void = if (@import("builtin").is_test) .{} else {},
};
var state: State = .{};
pub fn staticStart() usize {
    return @intFromPtr(&state);
}
pub fn staticEnd() usize {
    return @intFromPtr(&state) + @sizeOf(State);
}

pub fn prepareBootMmio(rsdp: u64) void {
    state = .{};
    const fadt = acpi.find(rsdp, "FACP", 111) orelse return;
    if (acpi.find(rsdp, "ECDT", 66)) |ecdt| {
        if (acpi.find(rsdp, "APIC", 44)) |madt| discoverEc(ecdt, fadt, madt);
    }
    state.has_keyboard = has8042(fadt);
    if (!state.has_keyboard and state.ec == null) return;
    state.keyboard.phase = .madt;
    const madt = acpi.find(rsdp, "APIC", 44) orelse return;

    // FADT owns the SCI even on systems with no ECDT or usable EC driver.
    // Legacy sources are translated via the MADT; larger SCI_INT is a GSI.
    const sci = std.mem.readInt(u16, fadt[46..48], .little);
    state.reserved_sci = if (sci < 16)
        if (isaRoute(madt, @intCast(sci), abi.platform_irq_level | abi.platform_irq_active_low)) |r| r.gsi else |_| null
    else sci;
    state.keyboard.phase = .boot_uc_mapping;
    var snapshot: @import("arch/x86_64/mtrr.zig").CacheSnapshot = .{};
    if (!@import("arch/x86_64/mtrr.zig").captureCacheSnapshot(&snapshot)) return;
    var entries = Entries{ .bytes = madt };
    while (entries.next() catch return) |entry| {
        if (entry[0] != 1) continue;
        const ctl = controller(entry) catch return;
        // This is the serial pre-AP mapping phase, identical to HPET's UC
        // admission. No late cache change or identity RAM alias is permitted.
        if (!snapshot.rangeSupportsUncachedMapping(ctl.base, 4096) or !arch.mapBootMmioRange(ctl.base, 4096)) return;
    }
    state.prepared_madt = madt;
    state.keyboard.phase = .prepared;
}

pub fn retainRoutingTable() void {
    defer state.prepared_madt = null;
    const madt = state.prepared_madt orelse return;
    const scratch = @import("boot/boot_scratch.zig");
    const allocation = scratch.reservePersistent(madt.len) catch return;
    var loan: scratch.Borrow = .{};
    allocation.borrowInto(&loan) catch unreachable;
    @memcpy(loan.bytes() catch unreachable, madt);
    loan.end() catch unreachable;
    state.wired_madt = allocation.publishPersistent() catch unreachable;
}

fn regRead(registers: mmio.Borrow, index: u8) u32 {
    registers.write(u32, 0, index);
    return registers.read(u32, 0x10);
}
fn regWrite(registers: mmio.Borrow, index: u8, value: u32) void {
    registers.write(u32, 0, index);
    registers.write(u32, 0x10, value);
}
fn lockedRead(regs: mmio.Borrow, index: u8) u32 {
    const flags = lockSelector();
    defer unlockSelector(flags);
    return regRead(regs, index);
}
fn lockedWrite(regs: mmio.Borrow, index: u8, value: u32) void {
    const flags = lockSelector();
    defer unlockSelector(flags);
    regWrite(regs, index, value);
}

fn lowIndex(hw: *const Hardware) u8 {
    return 0x10 + hw.pin * 2;
}
fn routeLow(hw: *const Hardware, masked: bool) u32 {
    return hw.vector |
        (if (hw.descriptor.irq_flags & abi.platform_irq_active_low != 0) @as(u32, 1 << 13) else 0) |
        (if (hw.descriptor.irq_flags & abi.platform_irq_level != 0) @as(u32, 1 << 15) else 0) |
        (if (masked) @as(u32, 1 << 16) else 0);
}

pub fn initialize() void {
    const madt = state.prepared_madt orelse return;
    if (state.has_keyboard) {
        if (keyboardRoute(madt)) |route| initializeRoute(&state.keyboard, madt, route) else |_| {}
    }
    if (state.ec) |ec| {
        state.sci.descriptor = ec.descriptor;
        if (ec.descriptor.irq_flags & abi.platform_irq_level != 0)
            initializeRoute(&state.sci, madt, .{ .gsi = @intCast(ec.descriptor.gsi), .flags = ec.descriptor.irq_flags });
    }
}
// A firmware RTE vector can be retired by draining it only if every CPU has a
// gate that services it: the native device range, or the legacy timer vector
// firmware commonly leaves in masked pins (e.g. RTE 0x10120 for a PCI INTx).
fn firmwareVectorDrainable(vector: u8) bool {
    return vector == arch.legacy_timer_vector or
        (vector >= interrupt_vector and vector < @import("pci.zig").interrupt_vector_end_exclusive);
}

fn initializeRoute(hw: *Hardware, madt: []const u8, route: Route) void {
    defer if (!hw.ready) @import("kernel_log.zig").writeFmt("platform: resource={} unavailable phase={s}\n",
        .{ hw.descriptor.resource_id, @tagName(hw.phase) });
    // A legacy IOAPIC destination is not an IRTE. Never interpret it as one
    // when firmware or a future IOMMU implementation owns interrupt remapping.
    hw.phase = .interrupt_remapping;
    if (!@import("iommu.zig").legacyInterruptRoutingAllowed()) return;
    hw.phase = .destination;
    const destination = legacyDestination(lapic.localApicId()) orelse return;
    hw.phase = .controller_geometry;
    var selected: ?mmio.Borrow = null;
    var selected_pin: u8 = 0;
    var outer = Entries{ .bytes = madt };
    while (outer.next() catch return) |entry| {
        if (entry[0] != 1) continue;
        const ctl = controller(entry) catch return;
        if (smp.explicitUcMmioStatus(ctl.base, 4096) != .ready) return;
        const registers = arch.kernelMmioBorrow(ctl.base, 4096) orelse return;
        const version = lockedRead(registers, 1);
        const geometry = controllerGeometry(ctl, version, lockedRead(registers, 0)) catch return;
        const end = geometry.end;
        // Reject duplicate controller identities/apertures and overlapping GSI
        // intervals, even when only one interval contains the keyboard pin.
        var inner = Entries{ .bytes = madt };
        while (inner.next() catch return) |other_entry| {
            if (other_entry.ptr == entry.ptr) break;
            if (other_entry[0] != 1) continue;
            const other = controller(other_entry) catch return;
            if (other.base == ctl.base or other.id == ctl.id) return;
            if (smp.explicitUcMmioStatus(other.base, 4096) != .ready) return;
            const other_registers = arch.kernelMmioBorrow(other.base, 4096) orelse return;
            const other_geometry = controllerGeometry(other, lockedRead(other_registers, 1), lockedRead(other_registers, 0)) catch return;
            const other_end = other_geometry.end;
            if (ctl.gsi_base < other_end and other.gsi_base < end) return;
        }
        if (route.gsi >= ctl.gsi_base and route.gsi < end) {
            if (selected != null) return;
            selected = registers;
            selected_pin = @intCast(route.gsi - ctl.gsi_base);
        }
    }
    hw.registers = selected orelse return;
    hw.pin = selected_pin;
    hw.destination = destination;
    hw.descriptor.gsi = route.gsi;
    hw.descriptor.irq_flags = route.flags;
    // First mask the old route without changing its vector/destination. APs
    // have not entered userland; drain old CPU delivery before replacing it.
    const registers = hw.registers.?;
    const old_low = lockedRead(registers, lowIndex(hw));
    hw.phase = .firmware_route;
    // A late PCI grant can take over only an inactive, masked firmware pin.
    if ((hw.vector == gpio_vector or hw.vector >= pci.interrupt_vector_base) and
        (old_low & ((1 << 16) | (1 << 14) | (1 << 12)) != (1 << 16))) return;
    @import("kernel_log.zig").writeFmt("platform: firmware RTE low=0x{x} high=0x{x} GSI={} destination={}\n", .{
        old_low, lockedRead(registers, lowIndex(hw) + 1), route.gsi, destination,
    });
    hw.rte_touched = true;
    lockedWrite(registers, lowIndex(hw), old_low | (1 << 16));
    if (lockedRead(registers, lowIndex(hw)) & (1 << 16) == 0) return;
    // Firmware may have used another vector. Do not assume our vector's drain
    // proves retirement of firmware's pending LAPIC delivery.
    const old_vector: u8 = @truncate(old_low);
    hw.phase = .firmware_drain;
    if (old_vector >= 32) {
        // Unknown firmware vectors have no native handler. Servicing one
        // during STI/drain would fault rather than prove safe retirement.
        if (!firmwareVectorDrainable(old_vector)) return;
        // Masked with delivery status and remote IRR clear stops new and
        // in-IOAPIC deliveries, but not an edge already latched in a LAPIC
        // IRR/ISR. Drain even a pin firmware left masked.
        if (!smp.drainInterruptRange(old_vector, 1)) return;
    } else if (old_low & (1 << 16) == 0) return;
    if (lockedRead(registers, lowIndex(hw)) & ((1 << 12) | (1 << 14)) != 0) return;
    hw.phase = .native_route;
    lockedWrite(registers, lowIndex(hw) + 1, @as(u32, hw.destination) << 24);
    lockedWrite(registers, lowIndex(hw), routeLow(hw, true));
    if (!(NativeIo{ .hw = hw }).maskAndDrain()) return;
    hw.ready = true;
    hw.phase = .ready;
    @import("kernel_log.zig").writeFmt("platform: resource={} GSI={} flags={} vector=0x{x} masked\n", .{ hw.descriptor.resource_id, route.gsi, route.flags, hw.vector });
}

const NativeIo = struct {
    hw: *Hardware = &state.keyboard,
    fn setMask(self: @This(), masked: bool) bool {
        const flags = lockSelector();
        defer unlockSelector(flags);
        return self.setMaskLocked(masked);
    }
    fn setMaskLocked(self: @This(), masked: bool) bool {
        const hw = self.hw;
        if (comptime @import("builtin").is_test) {
            state.test_io.masked = masked;
            return true;
        }
        const registers = hw.registers orelse return false;
        const before = regRead(registers, lowIndex(hw));
        if ((before & ~@as(u32, (1 << 12) | (1 << 14) | (1 << 16))) != routeLow(hw, false) or
            regRead(registers, lowIndex(hw) + 1) != @as(u32, hw.destination) << 24) return false;
        // Preserve status bits even on implementations exposing Remote IRR
        // as writable. Masking must never manufacture the drain's evidence.
        regWrite(registers, lowIndex(hw), maskWord(before, masked));
        const readback = regRead(registers, lowIndex(hw));
        // Hardware status is not route configuration. Every owned route bit
        // and the physical 8-bit destination must match what we programmed.
        return (readback & ~@as(u32, (1 << 12) | (1 << 14))) == routeLow(hw, masked) and
            regRead(registers, lowIndex(hw) + 1) == @as(u32, hw.destination) << 24;
    }
    fn maskAndDrain(self: @This()) bool {
        if (!self.setMask(true)) return false;
        if (comptime @import("builtin").is_test) return state.test_io.drain_ok;
        if (!smp.drainInterruptRange(self.hw.vector, 1)) return false;
        const flags = lockSelector();
        defer unlockSelector(flags);
        const hw = self.hw;
        const registers = hw.registers.?;
        return regRead(registers, lowIndex(hw)) & ((1 << 12) | (1 << 14)) == 0;
    }
};

// IOREGSEL and IOWIN form a single transaction shared by every pin on
// the controller. The SCI handler must mask before EOI without acquiring K.
// Boot-time register writes run before IRQ leases can be published.
fn lockSelector() u64 {
    const flags = if (@import("builtin").is_test) 0 else asm volatile ("pushfq; popq %[flags]; cli"
        : [flags] "=r" (-> u64), : : .{ .memory = true });
    while (@cmpxchgWeak(u8, &state.selector_lock, 0, 1, .acquire, .monotonic) != null)
        std.atomic.spinLoopHint();
    return flags;
}
fn unlockSelector(flags: u64) void {
    @atomicStore(u8, &state.selector_lock, 0, .release);
    if (!@import("builtin").is_test and flags & (1 << 9) != 0)
        asm volatile ("sti" ::: .{ .memory = true });
}

fn maskWord(before: u32, masked: bool) u32 {
    return (before & ~@as(u32, 1 << 16)) | (if (masked) @as(u32, 1 << 16) else 0);
}

fn discoverEc(ecdt: []const u8, fadt: []const u8, madt: []const u8) void {
    const ec = power.ecResources(ecdt, fadt) orelse return;
    const line = power.gpeLine(fadt, ec.gpe) orelse return;
    const ports = [_]u16{ ec.data, ec.command, line.status, line.enable };
    for (ports, 0..) |port, i| {
        if (port == 0x60 or port == 0x64 or std.mem.indexOfScalar(u16, ports[0..i], port) != null) return;
    }
    if (power.modeRegisters(fadt)) |mode| {
        var conflict = false;
        for (ports ++ [_]u16{ 0x60, 0x64 }) |port| {
            if (mode.command == port) conflict = true;
            for (mode.control) |control|
                if (control != 0 and port >= control and port - control <= 1) { conflict = true; };
        }
        if (!conflict) state.mode = mode;
    }
    // On x86 a conforming legacy SCI defaults to level/low. MADT source
    // overrides can select another pin and set polarity explicitly.
    if (ec.sci >= 16) return;
    const route = isaRoute(madt, @intCast(ec.sci), abi.platform_irq_level | abi.platform_irq_active_low) catch return;
    state.ec = .{ .descriptor = .{
        .resource_id = @intFromEnum(ResourceId.acpi_ec), .kind = abi.platform_device_acpi_ec,
        .data_port = ec.data, .command_port = ec.command, .irq = ec.sci,
        .gsi = route.gsi, .irq_flags = route.flags, .flags = abi.platform_flag_ecdt | abi.platform_flag_controller_write,
    }, .gpe = line };
}

fn keyboardCount() usize {
    return @intFromBool(state.keyboard.ready and !state.ownership.poisoned);
}
pub fn publishGpio() void {
    state.gpio_present = true;
}
fn ecCount() usize {
    return @intFromBool(state.ec != null and !state.ec_owner.poisoned);
}
pub fn count() usize {
    return keyboardCount() + ecCount() + @intFromBool(state.gpio_present and !state.gpio_owner.poisoned);
}
pub fn at(index: usize) ?Descriptor {
    if (index >= count()) return null;
    if (index == keyboardCount() + ecCount()) return state.gpio.descriptor;
    return if (index < keyboardCount()) state.keyboard.descriptor else state.ec.?.descriptor;
}
pub fn descriptorFor(grant: Grant) ?Descriptor {
    if (!valid(grant)) return null;
    if (grant.resource == .gpio) return state.gpio.descriptor;
    return if (grant.resource == .acpi_ec) state.ec.?.descriptor else state.keyboard.descriptor;
}
pub fn claim(index: usize) ?Grant {
    const desc = at(index) orelse return null;
    return resourceOwner(@enumFromInt(desc.kind)).claim();
}
pub fn release(grant: Grant) void {
    resourceOwner(grant.resource).release(grant);
}
pub fn valid(grant: Grant) bool {
    return switch (grant.resource) {
        .i8042 => state.keyboard.ready and state.ownership.valid(grant),
        .gpio => state.gpio_present and state.gpio_owner.valid(grant),
        .acpi_ec => state.ec != null and state.ec_owner.valid(grant),
    };
}
fn resourceOwner(id: ResourceId) *Ownership {
    if (id == .gpio) return &state.gpio_owner;
    return if (id == .acpi_ec) &state.ec_owner else &state.ownership;
}
fn hardware(id: ResourceId) *Hardware {
    if (id == .gpio) return &state.gpio;
    return if (id == .acpi_ec) &state.sci else &state.keyboard;
}
pub fn hasIrq(grant: Grant) bool {
    return valid(grant) and hardware(grant.resource).ready;
}
pub fn acquireIrq(grant: Grant) ?IrqGrant {
    if (!hasIrq(grant)) return null;
    const irq = resourceOwner(grant.resource).acquireIrq(grant, NativeIo{ .hw = hardware(grant.resource) }) orelse return null;
    // acquireIrq drained all CPUs and left the line masked for this epoch.
    if (grant.resource == .acpi_ec) state.sci_count = 0;
    if (grant.resource == .gpio) state.gpio_count = 0;
    return irq;
}
pub fn irqValid(grant: IrqGrant) bool {
    return resourceOwner(grant.device.resource).irqValid(grant);
}
pub fn quiesce(grant: IrqGrant) bool {
    return irqValid(grant) and (NativeIo{ .hw = hardware(grant.device.resource) }).maskAndDrain();
}
pub fn retire(grant: IrqGrant) bool {
    return resourceOwner(grant.device.resource).retire(grant, NativeIo{ .hw = hardware(grant.device.resource) });
}
/// K excludes claim and unmask across successful quiesce and commit.
pub fn commitRetirement(grant: IrqGrant) void {
    std.debug.assert(irqValid(grant));
    const ownership = resourceOwner(grant.device.resource);
    @atomicStore(u64, &ownership.active_epoch, 0, .release);
    ownership.release(grant.device);
}
pub fn closeIrq(grant: IrqGrant) void {
    if (!irqValid(grant)) return;
    if (retire(grant)) return;
    const ownership = resourceOwner(grant.device.resource);
    ownership.poisoned = true;
    @atomicStore(u64, &ownership.active_epoch, 0, .release);
    ownership.release(grant.device);
}
pub fn setMask(grant: IrqGrant, masked: bool) bool {
    if (!irqValid(grant) or (grant.device.resource != .i8042 and !masked)) return false;
    return if (masked) quiesce(grant) else (NativeIo{ .hw = hardware(grant.device.resource) }).setMask(false);
}
pub fn rearmLevel(grant: IrqGrant, consumed: u64) bool {
    if (grant.device.resource == .i8042 or !irqValid(grant)) return false;
    const flags = lockSelector();
    defer unlockSelector(flags);
    // The hard IRQ increments before publishing the event. A delayed
    // completion from an older interrupt may never re-enable the line.
    if (consumed != (if (grant.device.resource == .gpio) state.gpio_count else state.sci_count)) return false;
    return (NativeIo{ .hw = hardware(grant.device.resource) }).setMaskLocked(false);
}
pub fn interruptSourceFor(id: ResourceId) ?IrqGrant {
    const ownership = resourceOwner(id);
    const epoch = @atomicLoad(u64, &ownership.active_epoch, .acquire);
    if (epoch == 0) return null;
    return .{ .device = .{ .resource = id, .generation = ownership.generation }, .epoch = epoch };
}
pub fn interruptSource() ?IrqGrant {
    return interruptSourceFor(.i8042);
}
pub fn maskLevelBeforeEoi(id: ResourceId) bool {
    if (id == .i8042 or !hardware(id).ready) return false;
    const flags = lockSelector();
    defer unlockSelector(flags);
    if (!(NativeIo{ .hw = hardware(id) }).setMaskLocked(true)) return false;
    if (@atomicLoad(u64, &resourceOwner(id).active_epoch, .acquire) != 0) {
        const counter = if (id == .gpio) &state.gpio_count else &state.sci_count;
        counter.* +%= 1;
    }
    return true;
}
fn lineForVector(vector: u8) ?*WiredLine {
    if (vector < pci.interrupt_vector_base or vector >= pci.interrupt_vector_end_exclusive) return null;
    const offset = vector - pci.interrupt_vector_base;
    if (offset % pci.interrupt_vectors_per_device != 0) return null;
    return &state.wired[offset / pci.interrupt_vectors_per_device];
}

pub fn wiredLine(device: u64) ?*WiredLine {
    const vector = pci.interruptVectorBaseForResourceId(device) orelse return null;
    const line = lineForVector(vector) orelse return null;
    return if (@atomicLoad(u64, &line.device, .acquire) == device) line else null;
}

// Bootstrap checked other enabled ACPI devices and PCI routing tables. The
// kernel additionally excludes native routes and compatibility IDE decoding.
pub fn bindGpio(gsi: u32) bool {
    const madt = state.wired_madt orelse return false;
    if (!state.gpio_present or state.gpio_owner.references != 0 or state.gpio_gsi != null or
        (state.reserved_sci orelse return false) == gsi or gsi == state.keyboard.descriptor.gsi or
        gsi < 3 or !checkedTable(madt, "APIC", 44)) return false;
    var entries = Entries{ .bytes = madt };
    while (entries.next() catch return false) |entry| {
        if (entry[0] == 2 or entry[0] == 3) {
            if (entry.len != (if (entry[0] == 2) @as(usize, 10) else 8) or read32(entry, 4) == gsi) return false;
        }
    }
    for (0..pci.bootFunctionCount()) |index| {
        const function = pci.bootFunctionAt(index) orelse return false;
        if (function.class_code >> 8 == 0x0101 and (gsi == 14 or gsi == 15)) return false;
    }
    for (&state.wired) |*other| if (other.reserved_gsi == gsi) return false;
    state.gpio_gsi = gsi;
    initializeRoute(&state.gpio, madt, .{ .gsi = gsi, .flags = abi.platform_irq_level | abi.platform_irq_active_low });
    if (!state.gpio.rte_touched) state.gpio_gsi = null;
    return state.gpio.ready;
}

pub fn bindWired(device: u64, pin: u32, gsi: u32) bool {
    const madt = state.wired_madt orelse return false;
    if (pin < 1 or pin > 4 or gsi < 16 or !checkedTable(madt, "APIC", 44)) return false;
    const loc = pci.locationFromResourceId(device) orelse return false;
    if (loc.bus != 0 or pci.readConfigU8(loc, 0x3d) != pin or
        pci.readConfigU8(loc, 0x0e) & 0x7f != 0 or pci.readVendorId(loc) == 0xffff) return false;
    // This owner handles wired-only endpoints. MSI-capable functions need
    // arbitration with programmable message sources before sharing a vector.
    if (pci.readConfigU16(loc, 6) & 0x10 != 0) {
        var cap = pci.readConfigU8(loc, 0x34);
        var visited: u64 = 0;
        while (cap != 0) {
            if (cap < 0x40 or cap & 3 != 0) return false;
            const bit = @as(u64, 1) << @as(u6, @intCast(cap / 4));
            if (visited & bit != 0) return false;
            visited |= bit;
            const header = pci.readConfigU16(loc, cap);
            if (@as(u8, @truncate(header)) == 5 or @as(u8, @truncate(header)) == 0x11) return false;
            cap = @truncate(header >> 8);
        }
    }
    var entries = Entries{ .bytes = madt };
    while (entries.next() catch return false) |e| {
        if (e[0] == 2 or e[0] == 3) {
            if (e.len != (if (e[0] == 2) @as(usize, 10) else 8) or read32(e, 4) == gsi) return false;
        }
    }
    if ((state.reserved_sci orelse return false) == gsi or state.gpio_gsi == gsi) return false;
    for (&state.wired) |*other| if (other.device == device or other.reserved_gsi == gsi) return false;
    const index = pci.unusedInterruptBlock(device) orelse return false;
    const vector = pci.interrupt_vector_base + @as(u8, @intCast(index)) * pci.interrupt_vectors_per_device;
    const line = lineForVector(vector).?;
    if (line.reserved_gsi != null) return false;
    // Once RTE programming begins, any failed readback leaves this pin
    // reserved until reboot. Never hand an ambiguous route to another owner.
    line.reserved_gsi = gsi;
    line.hw = .{ .vector = vector, .descriptor = .{ .resource_id = device } };
    initializeRoute(&line.hw, madt, .{ .gsi = gsi, .flags = abi.platform_irq_level | abi.platform_irq_active_low });
    if (!line.hw.rte_touched) {
        line.* = .{};
        return false;
    }
    if (!pci.registerInterruptRoute(device, index)) unreachable;
    if (!line.hw.ready) {
        line.poisoned = true;
        @atomicStore(u64, &line.device, device, .release);
        return false;
    }
    @atomicStore(u64, &line.device, device, .release);
    return true;
}

pub fn acquireWired(device: u64) bool {
    const line = wiredLine(device) orelse return false;
    if (line.leased or line.poisoned or !(NativeIo{ .hw = &line.hw }).maskAndDrain()) return false;
    const flags = lockSelector();
    defer unlockSelector(flags);
    line.count = 0;
    line.leased = true;
    return true;
}

pub fn maskWired(device: u64, masked: bool, consumed: u64) bool {
    const line = wiredLine(device) orelse return false;
    const flags = lockSelector();
    defer unlockSelector(flags);
    return line.leased and !line.poisoned and (masked or line.count == consumed) and
        (NativeIo{ .hw = &line.hw }).setMaskLocked(masked);
}

pub fn quiesceWired(device: u64) bool {
    const line = wiredLine(device) orelse return false;
    return line.leased and (NativeIo{ .hw = &line.hw }).maskAndDrain();
}

pub fn releaseWired(device: u64, drained: bool) bool {
    const line = wiredLine(device) orelse return false;
    const ok = drained or quiesceWired(device);
    const flags = lockSelector();
    defer unlockSelector(flags);
    line.leased = false;
    line.poisoned = !ok;
    return ok;
}

pub fn maskWiredBeforeEoi(vector: u8) void {
    const line = lineForVector(vector) orelse return;
    if (@atomicLoad(u64, &line.device, .acquire) == 0 or !line.hw.ready) return;
    const flags = lockSelector();
    defer unlockSelector(flags);
    if (!(NativeIo{ .hw = &line.hw }).setMaskLocked(true)) @panic("PCI INTx mask before EOI failed");
    if (line.leased) line.count +%= 1;
}

pub fn interruptGsi(id: ResourceId) u64 {
    return hardware(id).descriptor.gsi;
}
pub fn ioAllowed(grant: Grant, port: u64, width: u64, write: bool, controller_write: bool, value: u64) bool {
    if (!valid(grant) or grant.resource == .gpio) return false;
    if (grant.resource == .i8042) return pioBounds(port, width, write, controller_write, value);
    const ec = state.ec.?;
    if (state.mode) |mode| {
        if (!write and width == 2 and port != 0 and (port == mode.control[0] or port == mode.control[1])) return true;
        if (write and width == 1 and port != 0 and port == mode.command)
            return controller_write and value == mode.enable and state.ec_owner.active_epoch != 0;
    }
    return width == 1 and (!write or (value <= 255 and controller_write)) and
        (port == ec.descriptor.command_port or port == ec.descriptor.data_port or
        port == ec.gpe.status or port == ec.gpe.enable);
}
fn pioBounds(port: u64, width: u64, write: bool, controller_write: bool, value: u64) bool {
    // The controller's command/data state survives FD attenuation and owner
    // handoff. A data-port byte can complete D1/output-port and reset the CPU.
    // Treat every write as controller authority without decoding driver policy.
    return width == 1 and (port == 0x60 or port == 0x64) and
        (!write or (value <= 255 and controller_write));
}
pub fn ioRead(grant: Grant, port: u16) u8 {
    if (grant.resource == .acpi_ec) {
        if (state.mode) |mode| {
            if (port == mode.control[0] or port == mode.control[1]) return sciEnabled(port);
        }
    }
    const byte = rawRead(port);
    if (grant.resource == .acpi_ec) {
        const line = state.ec.?.gpe;
        if (port == line.status or port == line.enable) return byte & line.mask;
    }
    return byte;
}
fn sciEnabled(port: u16) u8 {
    if (@import("builtin").is_test) return 0;
    const word = asm volatile ("inw %[port], %[value]" : [value] "={ax}" (-> u16), : [port] "{dx}" (port));
    return @intCast(word & 1);
}
fn rawRead(port: u16) u8 {
    if (comptime @import("builtin").is_test) {
        state.test_io.operations += 1;
        return 0x5a;
    }
    return asm volatile ("inb %[port], %[value]"
        : [value] "={al}" (-> u8),
        : [port] "{dx}" (port),
    );
}
pub fn ioWrite(grant: Grant, port: u16, byte: u8) void {
    var value = byte;
    if (grant.resource == .acpi_ec) {
        if (state.mode) |mode| {
            if (port == mode.command) {
                // The firmware transition is asynchronous. ACPICA polls SCI_EN.
                // Do not repeat an SMI for pending requests or future owners.
                if (state.mode_requested or sciEnabled(mode.control[0]) != 0) return;
                state.mode_requested = true;
            }
        }
        const line = state.ec.?.gpe;
        // W1C status never echoes a sibling GPE. K serializes EC enable
        // updates with other native owners of the same register byte.
        if (port == line.status) value &= line.mask;
        if (port == line.enable) value = (rawRead(port) & ~line.mask) | (byte & line.mask);
    }
    if (comptime @import("builtin").is_test) {
        state.test_io.operations += 1;
        state.test_io.last_write = value;
        return;
    }
    asm volatile ("outb %[value], %[port]"
        :
        : [value] "{al}" (value),
          [port] "{dx}" (port),
        : .{ .memory = true });
}

pub const TestSupport = if (@import("builtin").is_test) struct {
    pub fn begin() void {
        state = .{ .keyboard = .{ .ready = true } };
    }
    pub fn end() void {
        std.debug.assert(state.ownership.references == 0);
        state = .{};
    }
    pub fn masked() bool {
        return state.test_io.masked;
    }
    pub fn failDrain(fail: bool) void {
        state.test_io.drain_ok = !fail;
    }
    pub fn references() u32 {
        return state.ownership.references;
    }
    pub fn ioOperations() usize {
        return state.test_io.operations;
    }
} else struct {};

fn fixtureChecksum(bytes: []u8) void {
    std.mem.writeInt(u32, bytes[4..8], @intCast(bytes.len), .little);
    bytes[9] = 0;
    var sum: u8 = 0;
    for (bytes) |byte| sum +%= byte;
    bytes[9] = 0 -% sum;
}

test "platform firmware RTE vectors drain only through serviced gates" {
    try std.testing.expect(firmwareVectorDrainable(arch.legacy_timer_vector));
    try std.testing.expect(firmwareVectorDrainable(interrupt_vector));
    try std.testing.expect(firmwareVectorDrainable(@import("pci.zig").interrupt_vector_end_exclusive - 1));
    for ([_]u8{ 0x21, 0x40, 0x41, 0x42, interrupt_vector - 1, @import("pci.zig").interrupt_vector_end_exclusive, 0xf0 }) |vector|
        try std.testing.expect(!firmwareVectorDrainable(vector));
}

test "platform FADT presence requires checked explicit 8042 evidence" {
    var fadt: [111]u8 = @splat(0);
    @memcpy(fadt[0..4], "FACP");
    fadt[8] = 6;
    fixtureChecksum(&fadt);
    try std.testing.expect(!has8042(&fadt));
    fadt[109] = 2;
    fixtureChecksum(&fadt);
    try std.testing.expect(has8042(&fadt));
    fadt[8] = 1;
    fixtureChecksum(&fadt);
    try std.testing.expect(!has8042(&fadt));
    fadt[8] = 6;
    fixtureChecksum(&fadt);
    try std.testing.expect(!has8042(fadt[0..110]));
    fadt[110] = 1;
    try std.testing.expect(!has8042(&fadt));
    fixtureChecksum(&fadt);
    try std.testing.expect(has8042(&fadt));
    fadt[109] = 1;
    fixtureChecksum(&fadt);
    try std.testing.expect(!has8042(&fadt));
}

test "platform MADT keyboard ISO admits exact ISA route and rejects malformed shared reserved flags" {
    var madt: [66]u8 = @splat(0);
    @memcpy(madt[0..4], "APIC");
    @memcpy(madt[44..56], &[_]u8{ 1, 12, 2, 0, 0, 0, 0xc0, 0xfe, 0, 0, 0, 0 });
    @memcpy(madt[56..66], &[_]u8{ 2, 10, 0, 1, 17, 0, 0, 0, 15, 0 });
    fixtureChecksum(&madt);
    const route = try keyboardRoute(&madt);
    try std.testing.expectEqual(@as(u32, 17), route.gsi);
    try std.testing.expectEqual(abi.platform_irq_level | abi.platform_irq_active_low, route.flags);
    for ([_]u8{ 2, 8, 16, 255 }) |flags| {
        madt[64] = flags;
        fixtureChecksum(&madt);
        try std.testing.expectError(error.Invalid, keyboardRoute(&madt));
    }
    madt[64] = 0;
    madt[60] = 9;
    fixtureChecksum(&madt);
    try std.testing.expectError(error.Invalid, keyboardRoute(&madt));
    madt[60] = 1;
    fixtureChecksum(&madt);
    try std.testing.expectEqual(@as(u32, 1), (try keyboardRoute(&madt)).gsi);
    madt[58] = 1;
    fixtureChecksum(&madt);
    try std.testing.expectError(error.Invalid, keyboardRoute(&madt));
    madt[58] = 0;
    madt[57] = 11;
    fixtureChecksum(&madt);
    try std.testing.expectError(error.Invalid, keyboardRoute(&madt));
    madt[57] = 0;
    fixtureChecksum(&madt);
    try std.testing.expectError(error.Invalid, keyboardRoute(&madt));
    // NEC's non-keyboard overrides must not steal IRQ1 or impose their flags.
    madt[57] = 10;
    madt[59] = 9;
    madt[60] = 9;
    madt[64] = 13;
    fixtureChecksum(&madt);
    try std.testing.expectEqual(Route{}, try keyboardRoute(&madt));
}

test "platform PIO exact port width and reset authority boundary" {
    try std.testing.expect(!pioBounds(0x60, 1, true, false, 255));
    try std.testing.expect(pioBounds(0x60, 1, true, true, 255));
    try std.testing.expect(pioBounds(0x64, 1, false, false, 0));
    try std.testing.expect(!pioBounds(0x64, 1, true, false, 0));
    try std.testing.expect(pioBounds(0x64, 1, true, true, 0xfe));
    for ([_]u64{ 0, 0x5f, 0x61, 0x63, 0x65, 0x10060, std.math.maxInt(u64) }) |port|
        try std.testing.expect(!pioBounds(port, 1, true, true, 0));
    for ([_]u64{ 0, 2, 4, 8, 256 }) |width|
        try std.testing.expect(!pioBounds(0x60, width, false, false, 0));
    try std.testing.expect(!pioBounds(0x60, 1, true, true, 256));
}

test "platform IOAPIC geometry APIC destination and mask preserve hardware status" {
    try std.testing.expectEqual(@as(?u8, 255), legacyDestination(255));
    try std.testing.expect(legacyDestination(256) == null);
    try std.testing.expect(legacyDestination(std.math.maxInt(u32)) == null);
    const ctl = Controller{ .base = 0xfec00000, .gsi_base = 0, .id = 2 };
    try std.testing.expectEqual(@as(u32, 120), (try controllerGeometry(ctl, (119 << 16) | 0x20, 2 << 24)).end);
    try std.testing.expectError(error.Invalid, controllerGeometry(ctl, (120 << 16) | 0x20, 2 << 24));
    try std.testing.expectError(error.Invalid, controllerGeometry(ctl, 0xffffffff, 2 << 24));
    try std.testing.expectError(error.Invalid, controllerGeometry(ctl, 0x20, 3 << 24));
    var overflow = ctl;
    overflow.gsi_base = std.math.maxInt(u32);
    try std.testing.expectError(error.Invalid, controllerGeometry(overflow, 0x20, 2 << 24));
    const status: u32 = (1 << 12) | (1 << 14);
    const route: u32 = @as(u32, interrupt_vector) | (1 << 13) | (1 << 15);
    try std.testing.expectEqual(route | status | (1 << 16), maskWord(route | status, true));
    try std.testing.expectEqual(route | status, maskWord(route | status | (1 << 16), false));
}

test "platform IRQ lease survives device close, drain failure blocks reuse, epochs reject aliases" {
    const Fake = struct {
        drained: bool,
        fn maskAndDrain(self: @This()) bool {
            return self.drained;
        }
    };
    var owner = Ownership{};
    const grant = owner.claim().?;
    try std.testing.expect(owner.claim() == null);
    const irq = owner.acquireIrq(grant, Fake{ .drained = true }).?;
    try std.testing.expect(owner.acquireIrq(grant, Fake{ .drained = true }) == null);
    owner.release(grant);
    try std.testing.expect(owner.valid(grant));
    try std.testing.expect(!owner.retire(irq, Fake{ .drained = false }));
    try std.testing.expect(owner.irqValid(irq));
    try std.testing.expect(owner.claim() == null);
    try std.testing.expect(owner.retire(irq, Fake{ .drained = true }));
    const next = owner.claim().?;
    try std.testing.expect(!owner.valid(grant));
    const next_irq = owner.acquireIrq(next, Fake{ .drained = true }).?;
    try std.testing.expect(!owner.irqValid(irq));
    try std.testing.expect(next_irq.epoch != irq.epoch);
    try std.testing.expect(!owner.retire(irq, Fake{ .drained = true }));
    try std.testing.expect(owner.irqValid(next_irq));
    try std.testing.expect(owner.retire(next_irq, Fake{ .drained = true }));
    owner.release(next);
    const failing = owner.claim().?;
    try std.testing.expect(owner.acquireIrq(failing, Fake{ .drained = false }) == null);
    owner.release(failing);
    try std.testing.expectEqual(@as(u32, 0), owner.references);
    try std.testing.expect(owner.claim() == null);
}

test "platform EC capability isolates register bytes, GPE siblings and keyboard ownership" {
    TestSupport.begin();
    defer TestSupport.end();
    var madt: [44]u8 = @splat(0);
    @memcpy(madt[0..4], "APIC");
    fixtureChecksum(&madt);
    var ecdt: [66]u8 = @splat(0);
    var fadt: [116]u8 = @splat(0);
    ecdt[36..48].* = .{ 1, 8, 0, 1, 0x96, 1, 0, 0, 0, 0, 0, 0 };
    ecdt[48..60].* = .{ 1, 8, 0, 1, 0x92, 1, 0, 0, 0, 0, 0, 0 };
    ecdt[64] = 10;
    fadt[46] = 9;
    fadt[81] = 2;
    fadt[92] = 4;
    discoverEc(&ecdt, &fadt, &madt);
    const ec = claim(1).?;
    const keyboard = claim(0).?;
    defer release(keyboard);
    try std.testing.expectEqual(ResourceId.acpi_ec, ec.resource);
    try std.testing.expectEqual(abi.platform_irq_active_low | abi.platform_irq_level, descriptorFor(ec).?.irq_flags);
    try std.testing.expect(!ioAllowed(ec, 0x64, 1, true, true, 0));
    try std.testing.expect(!ioAllowed(keyboard, 0x196, 1, true, true, 0));
    try std.testing.expect(!ioAllowed(ec, 0x196, 1, true, false, 0));
    try std.testing.expect(!ioAllowed(ec, 0x192, 2, false, true, 0));
    try std.testing.expect(ioAllowed(ec, 0x192, 1, true, true, 0));
    try std.testing.expect(!ioAllowed(ec, 0x200, 1, false, true, 0));
    try std.testing.expect(ioAllowed(ec, 0x201, 1, true, true, 255));
    ioWrite(ec, 0x201, 255);
    try std.testing.expectEqual(@as(u8, 4), state.test_io.last_write);
    ioWrite(ec, 0x203, 255);
    try std.testing.expectEqual(@as(u8, 0x5e), state.test_io.last_write);
    try std.testing.expectEqual(@as(u8, 0), ioRead(ec, 0x203));
    state.sci.ready = true;
    const sci = acquireIrq(ec).?;
    try std.testing.expect(rearmLevel(sci, 0));
    try std.testing.expect(maskLevelBeforeEoi(.acpi_ec));
    try std.testing.expect(state.test_io.masked);
    try std.testing.expect(!rearmLevel(sci, 0));
    try std.testing.expect(rearmLevel(sci, 1));
    try std.testing.expect(!setMask(sci, false));
    closeIrq(sci);
    try std.testing.expect(!rearmLevel(sci, 1));
    release(ec);
    try std.testing.expect(!ioAllowed(ec, 0x196, 1, true, true, 0));
    try std.testing.expect(valid(keyboard));
}
