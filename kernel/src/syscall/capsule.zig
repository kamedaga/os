const dma_profile = @import("../lock_profile.zig");
const std = @import("std");
const abi_root = @import("kernel_abi_root");
const capsule_abi = abi_root.capsule_abi;
const interrupts = @import("../interrupts.zig");
const kernel = @import("../kernel.zig");
const pci = @import("../pci.zig");
const platform_device = @import("../platform_device.zig");
const user_copy = @import("../user_copy.zig");
const user_vm = @import("../memory/user_vm.zig");
const x86_platform = @import("../arch/x86_64/platform.zig");
const sc = @import("numbers.zig");
const iommu = @import("../iommu.zig");
const smp = @import("../smp.zig");
const kernel_log = @import("../kernel_log.zig");
const fd_syscalls = @import("fd.zig");

const TrapFrame = interrupts.TrapFrame;
const page_size: u64 = 4096;
const first_dynamic_fd: kernel.Fd = abi_root.fd_abi.first_dynamic_fd;

fn statusFromKernelError(err: kernel.KernelError) u64 {
    return switch (err) {
        kernel.KernelError.TableFull, kernel.KernelError.OutOfFreePages => sc.syscall_err_alloc,
        else => sc.syscall_err_invalid,
    };
}

pub fn bootPciClaimRights(class_code: u32) kernel.FdRights {
    // A bridge is observable topology, not a device-driver grant. Build this
    // allowlist independently so future endpoint rights cannot leak here.
    if (class_code >> 16 == 0x06) return .{
        .inspect = true,
        .dup = true,
        .transfer = true,
        .set_flags = true,
        .close = true,
        .query = true,
        .config_read = true,
    };
    return .{
        .inspect = true,
        .dup = true,
        .transfer = true,
        .set_flags = true,
        .close = true,
        .query = true,
        .config_read = true,
        .config_write = true,
        .derive_mmio = true,
        .derive_dma = true,
        .derive_irq = true,
        .mmio_map_read = true,
        .mmio_map_write = true,
        .cpu_read = true,
        .cpu_write = true,
        .dma_read = true,
        .dma_write = true,
        .irq_wait = true,
        .irq_ack = true,
        .bus_master = true,
    };
}

fn u32Arg(value: u64) ?u32 {
    if (value > @as(u64, std.math.maxInt(u32))) return null;
    return @intCast(value);
}

fn flagsArg(value: u64, known_mask: u64) ?u32 {
    if ((value & ~known_mask) != 0) return null;
    return u32Arg(value);
}

fn pageAlignDown(value: u64) u64 {
    return value & ~(page_size - 1);
}

fn pageAlignUp(value: u64) ?u64 {
    const aligned, const overflow = @addWithOverflow(value, page_size - 1);
    if (overflow != 0) return null;
    return pageAlignDown(aligned);
}

fn parseDmaDirection(value: u64) ?kernel.CapsuleDmaDirection {
    if (value > @as(u64, std.math.maxInt(u2))) return null;
    return std.enums.fromInt(kernel.CapsuleDmaDirection, @as(u2, @intCast(value)));
}

fn parseIrqKind(value: u64) ?kernel.CapsuleIrqKind {
    if (value > @as(u64, std.math.maxInt(u2))) return null;
    return std.enums.fromInt(kernel.CapsuleIrqKind, @as(u2, @intCast(value)));
}

fn deviceRequired(comptime fields: anytype) kernel.FdRights {
    var rights = kernel.FdRights{};
    rights.query = true;
    inline for (std.meta.fields(@TypeOf(fields))) |field| {
        @field(rights, field.name) = @field(fields, field.name);
    }
    return rights;
}

fn requireDeviceFd(state: *const kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, rights: kernel.FdRights) ?kernel.DeviceObject {
    const device = state.deviceObjectForFd(proc, fd, rights) orelse return null;
    if (device.device == 0) return null;
    _ = pci.locationFromResourceId(device.device) orelse return null;
    return device;
}

fn writePciBarInfo(h: anytype, proc: kernel.PrincipalId, out_va: u64, max_words: u64, info: pci.BarInfo) bool {
    if (max_words < @as(u64, @intCast(capsule_abi.bar_info_word_count))) return false;
    const end = info.end() orelse return false;
    var words: [capsule_abi.bar_info_word_count]u64 = undefined;
    words[capsule_abi.bar_info_start_index] = info.start;
    words[capsule_abi.bar_info_end_index] = end;
    words[capsule_abi.bar_info_size_index] = info.size;
    words[capsule_abi.bar_info_flags_index] = info.flags;
    for (words, 0..) |word, index| {
        const offset = @as(u64, @intCast(index)) * @sizeOf(u64);
        if (!h.write_user_u64(proc, out_va + offset, word)) return false;
    }
    return true;
}

const MmioCacheError = error{ NotReady, Invalid };

fn mmioCacheWithEvidence(flags: u64, evidence: smp.UcMinusMmioStatus) MmioCacheError!user_vm.MmioCache {
    return switch ((flags & capsule_abi.mmio_map_cache_mask) >> capsule_abi.mmio_map_cache_shift) {
        @intFromEnum(capsule_abi.MmioCache.uc) => .uc,
        @intFromEnum(capsule_abi.MmioCache.uc_minus) => switch (evidence) {
            .ready => .uc_minus,
            .cache_evidence_missing => error.NotReady,
            .unsafe_range => error.Invalid,
        },
        else => error.Invalid,
    };
}

fn mmioCacheForRange(flags: u64, paddr: u64, bytes: u64) MmioCacheError!user_vm.MmioCache {
    const kind = (flags & capsule_abi.mmio_map_cache_mask) >> capsule_abi.mmio_map_cache_shift;
    // Explicit UC does not require the UC_MINUS MTRR proof. Preserve its
    // existing admission path even when CPU cache evidence is unavailable.
    if (kind == @intFromEnum(capsule_abi.MmioCache.uc)) {
        if (bytes != 0 and !x86_platform.kernelDeviceCacheAllowed(paddr, bytes, false)) return error.Invalid;
        return .uc;
    }
    if (kind == @intFromEnum(capsule_abi.MmioCache.wc)) {
        if (bytes == 0 or ((paddr | bytes) & 4095) != 0 or
            paddr > std.math.maxInt(u64) - bytes) return error.Invalid;
        const proof = smp.wcMmioProof(paddr, bytes) catch |err| {
            kernel_log.writeFmt("mmio: WC proof refused paddr=0x{x} bytes=0x{x} cause={s}\n", .{ paddr, bytes, @errorName(err) });
            return switch (err) {
                error.CacheEvidenceMissing => error.NotReady,
                else => error.Invalid,
            };
        };
        // The same ABI status covers independent alias/admission refusals.
        // Keep the failing boundary visible without weakening its policy.
        if (@import("../boot/boot_diag.zig").enabled) {
            kernel_log.writeFmt("mmio: WC refused diagnostic GOP ownership paddr=0x{x} bytes=0x{x}\n", .{ paddr, bytes });
            return error.Invalid;
        }
        if (!x86_platform.kernelDeviceCacheAllowed(paddr, bytes, true)) {
            kernel_log.writeFmt("mmio: WC refused kernel physical cache admission paddr=0x{x} bytes=0x{x}\n", .{ paddr, bytes });
            return error.Invalid;
        }
        return user_vm.MmioCache.wcForPatSlot(proof.pat_slot) orelse error.Invalid;
    }
    if (kind != @intFromEnum(capsule_abi.MmioCache.uc_minus)) return error.Invalid;
    if (!x86_platform.kernelDeviceCacheAllowed(paddr, bytes, false)) return error.Invalid;
    return mmioCacheWithEvidence(flags, smp.ucMinusMmioStatus(paddr, bytes));
}

fn mmioCacheErrorStatus(err: MmioCacheError) u64 {
    return switch (err) {
        error.NotReady => sc.syscall_err_not_ready,
        error.Invalid => sc.syscall_err_invalid,
    };
}

fn flushRemovedWcPhysicalRange(base: u64, bytes: u64) void {
    user_copy.retirePhysCopyWindowsForRange(x86_platform.kernel_cr3_value, base, @intCast(bytes));
    // A syscall can execute on a process CR3; the kernel's own CR3 must be
    // invalidated explicitly rather than assuming readCr3() names it.
    user_copy.flushTlbAndCachesForCr3Range(x86_platform.kernel_cr3_value, base, @intCast(bytes));
}

test "MMIO cache admission distinguishes evidence, unsafe mode and explicit UC" {
    const uc = @as(u64, @intFromEnum(capsule_abi.MmioCache.uc)) << capsule_abi.mmio_map_cache_shift;
    const uc_minus = @as(u64, @intFromEnum(capsule_abi.MmioCache.uc_minus)) << capsule_abi.mmio_map_cache_shift;
    const wc = @as(u64, @intFromEnum(capsule_abi.MmioCache.wc)) << capsule_abi.mmio_map_cache_shift;
    try std.testing.expectEqual(user_vm.MmioCache.uc, try mmioCacheWithEvidence(uc, .cache_evidence_missing));
    try std.testing.expectEqual(user_vm.MmioCache.uc, try mmioCacheForRange(uc, 0, 0));
    try std.testing.expectEqual(user_vm.MmioCache.uc_minus, try mmioCacheWithEvidence(uc_minus, .ready));
    try std.testing.expectError(error.NotReady, mmioCacheWithEvidence(uc_minus, .cache_evidence_missing));
    try std.testing.expectError(error.Invalid, mmioCacheWithEvidence(uc_minus, .unsafe_range));
    try std.testing.expectError(error.Invalid, mmioCacheWithEvidence(wc, .ready));
    try std.testing.expectError(error.Invalid, mmioCacheForRange(wc, 0, 0));
    try std.testing.expectEqual(sc.syscall_err_not_ready, mmioCacheErrorStatus(error.NotReady));
    try std.testing.expectEqual(sc.syscall_err_invalid, mmioCacheErrorStatus(error.Invalid));
}

fn mapPciBarIntoUser(
    state: *kernel.KernelState,
    proc: kernel.PrincipalId,
    user_va: u64,
    map_size: u64,
    flags: u64,
    info: pci.BarInfo,
    page_offset: u64,
) bool {
    if ((user_va & (page_size - 1)) != 0 or (map_size & (page_size - 1)) != 0) return false;
    if (map_size == 0 or map_size > @as(u64, std.math.maxInt(usize))) return false;
    const paddr = pci.barMappingPaddr(info, page_offset, map_size) orelse return false;
    const cache = mmioCacheForRange(flags, paddr, map_size) catch return false;
    if ((flags & capsule_abi.mmio_map_flag_replace_existing) != 0) return false;
    const size_usize: usize = @intCast(map_size);
    if (!user_vm.lockVmTransaction(proc)) return false;
    defer user_vm.unlockVmTransaction(proc);
    // BAR mappings are intentionally outside the VMA/VMO model and carry a
    // close-time address identity in their FD.  Overwriting any existing VMA
    // or address-bound object here would leave stale metadata.  Keep both the
    // ordinary and replace-existing forms fail-closed until replacement can
    // update those owners atomically.
    if (!(state.userMapRangeIsFree(proc, user_va, map_size) catch false)) return false;
    if (user_vm.mapUserMmioLinearRegionWithProt(proc, user_va, paddr, size_usize, .{
        .read = true,
        .write = (flags & capsule_abi.mmio_map_flag_read_only) == 0,
        .exec = false,
    }, cache)) return true;
    return false;
}

const ResolvedDmaRange = struct {
    first_page_va: u64,
    first_page_offset: u64,
    page_count: usize,
    pages: []const u64,

    fn paddrs(self: ResolvedDmaRange) []const u64 {
        return self.pages;
    }
};

const DmaPolicyError = error{ Invalid, Map };

fn resolveUserDmaPages(
    state: *kernel.KernelState,
    free_list: *kernel.FreePageList,
    scratch: *@import("../memory/owned_storage.zig").Transaction,
    proc: kernel.PrincipalId,
    user_va: u64,
    size: u64,
    device_writes: bool,
    except_pinned_object: ?kernel.KernelObjectRef,
    allow_dma_mapping_aliases: bool,
) ?ResolvedDmaRange {
    if (user_va == 0 or size == 0) return null;
    const first_page_va = pageAlignDown(user_va);
    const offset = user_va - first_page_va;
    const span, const span_overflow = @addWithOverflow(offset, size);
    if (span_overflow != 0) return null;
    const page_span = pageAlignUp(span) orelse return null;
    const page_count = page_span / page_size;
    if (page_count == 0 or page_count > kernel.max_vmo_logical_pages) return null;
    if (page_span > std.math.maxInt(usize)) return null;
    // Only PFN values live in this invocation's workspace. DMA backing remains
    // owned by VMO/IOMMU lifetimes, including quarantine after failed invalidation.
    const pages = scratch.reserve(u64, @intCast(page_count), .replaceable) catch return null;

    if (!user_vm.lockAddressSpace(proc)) return null;
    defer user_vm.unlockAddressSpace(proc);
    const dma_conflict_sample = if (comptime dma_profile.enabled) dma_profile.stageBegin() else {};
    const dma_conflict = state.rangeConflictsWithDmaDerivation(
        proc,
        first_page_va,
        page_span,
        except_pinned_object,
        allow_dma_mapping_aliases,
        iommu.isActive(),
    );
    if (comptime dma_profile.enabled) dma_profile.stageEnd(.dma_conflict, dma_conflict_sample);
    if (dma_conflict) return null;
    const dma_pages_sample = if (comptime dma_profile.enabled) dma_profile.stageBegin() else {};
    defer if (comptime dma_profile.enabled) dma_profile.stageEnd(.dma_pages, dma_pages_sample);

    var page_index: u64 = 0;
    while (page_index < page_count) : (page_index += 1) {
        const page_delta, const delta_overflow = @mulWithOverflow(page_index, page_size);
        if (delta_overflow != 0) return null;
        const page_va, const va_overflow = @addWithOverflow(first_page_va, page_delta);
        if (va_overflow != 0) return null;
        const paddr = resolveDmaPageWithAddressSpaceLocked(
            state,
            free_list,
            proc,
            page_va,
            device_writes,
        ) orelse return null;
        pages[@intCast(page_index)] = paddr;
    }
    return .{
        .first_page_va = first_page_va,
        .first_page_offset = offset,
        .page_count = @intCast(page_count),
        .pages = pages,
    };
}

fn installResolvedDmaPage(
    proc: kernel.PrincipalId,
    page_va: u64,
    mapping: kernel.NativeVmaFaultMapping,
) ?u64 {
    if (mapping.paddr == 0 or (mapping.paddr & (page_size - 1)) != 0) return null;
    if (mapping.invalidate_size_bytes != 0) {
        if (mapping.invalidate_size_bytes > std.math.maxInt(usize)) return null;
        if (!user_vm.invalidatePresentUserLinearRegionPtes(
            proc,
            mapping.invalidate_start_va,
            @intCast(mapping.invalidate_size_bytes),
        )) return null;
    }
    var paddrs = [_]u64{mapping.paddr};
    if (user_vm.lookupUserMappedPaddrForVa(proc, page_va) != null) {
        if (!user_vm.remapTrustedUserPaddrsWithProt(proc, page_va, paddrs[0..], mapping.prot)) return null;
    } else if (!user_vm.mapLazyUserPaddrsWithProt(proc, page_va, paddrs[0..], mapping.prot)) {
        return null;
    }
    return mapping.paddr;
}

// The caller holds the process address-space lock across the whole scatter
// range. The resolvers take the shared VM-object lock only around their
// prepare/commit operations, matching the normal page-fault/COW path.
fn resolveDmaPageWithAddressSpaceLocked(
    state: *kernel.KernelState,
    free_list: *kernel.FreePageList,
    proc: kernel.PrincipalId,
    page_va: u64,
    device_writes: bool,
) ?u64 {
    const mode = state.nativeVmaDmaPinMode(proc, page_va, device_writes) orelse return null;
    switch (mode) {
        .cow_writable => {
            const mapping = user_copy.resolveNativeVmaCowMappingWithAddressSpaceLocked(
                state,
                free_list,
                proc,
                page_va,
                true,
                false,
            ) orelse return null;
            if (!mapping.prot.read or !mapping.prot.write) return null;
            return installResolvedDmaPage(proc, page_va, mapping);
        },
        .direct_writable, .read_only => {},
    }

    const write_access = mode == .direct_writable;
    // This is required even for an already-present PTE: unlike a bare PTE
    // lookup it validates that the VMA permits the requested DMA access.
    const mapping = user_copy.resolveNativeVmaFaultMappingWithAddressSpaceLocked(
        state,
        free_list,
        proc,
        page_va,
        write_access,
        false,
    ) orelse return null;
    if (!mapping.prot.read or (write_access and !mapping.prot.write)) return null;
    return installResolvedDmaPage(proc, page_va, mapping);
}

fn mapResolvedDmaPages(
    proc: kernel.PrincipalId,
    device: kernel.DmaDeviceId,
    iova_arg: u64,
    resolved: ResolvedDmaRange,
    readable: bool,
    writable: bool,
) DmaPolicyError!u64 {
    const sample = if (comptime dma_profile.enabled) dma_profile.stageBegin() else {};
    defer if (comptime dma_profile.enabled) dma_profile.stageEnd(.dma_iommu, sample);

    if (!iommu.isActive()) {
        const paddr = kernel.dmaAddressForResolvedPages(
            resolved.paddrs(),
            resolved.first_page_offset,
        ) orelse {
            @import("../kernel_log.zig").writeFmt(
                "dma derive noncontig owner={} va=0x{x} pages={}\n",
                .{ @intFromEnum(proc), resolved.first_page_va, resolved.page_count },
            );
            return DmaPolicyError.Invalid;
        };
        if (iova_arg != capsule_abi.dma_iova_kernel_choose and iova_arg != paddr)
            return DmaPolicyError.Invalid;
        return paddr;
    }
    const iova_base = if (iova_arg == capsule_abi.dma_iova_kernel_choose)
        iommu.allocIova(device, resolved.page_count) orelse return DmaPolicyError.Map
    else blk: {
        if ((iova_arg & (page_size - 1)) != resolved.first_page_offset)
            return DmaPolicyError.Invalid;
        const base = iommu.IovaAddress.fromInt(pageAlignDown(iova_arg));
        if (!iommu.reserveIova(device, base, resolved.page_count)) return DmaPolicyError.Map;
        break :blk base;
    };
    if (!iommu.mapPages(device, iova_base, resolved.paddrs(), readable, writable)) {
        iommu.freeIova(device, iova_base, resolved.page_count);
        return DmaPolicyError.Map;
    }
    return iova_base.toInt() + resolved.first_page_offset;
}

fn releaseDeviceIova(device: kernel.DmaDeviceId, iova: u64, size: u64) void {
    if (!iommu.isActive() or size == 0) return;
    const iova_base = pageAlignDown(iova);
    const span, const overflow = @addWithOverflow(iova - iova_base, size);
    if (overflow != 0) return;
    const aligned_span = pageAlignUp(span) orelse return;
    const page_count: usize = @intCast(aligned_span / page_size);
    if (!iommu.unmapRangeForDevice(device, .fromInt(iova), size)) return;
    iommu.freeIova(device, .fromInt(iova_base), page_count);
}

fn rightsForMmio(parent: kernel.FdRights, write: bool) kernel.FdRights {
    return .{
        .inspect = parent.inspect,
        .dup = parent.dup,
        // The payload contains owner-specific virtual-address identity.
        .transfer = false,
        .close = parent.close,
        .query = parent.query,
        .mmio_map_read = parent.mmio_map_read,
        .mmio_map_write = parent.mmio_map_write and write,
    };
}

fn rightsForDma(parent: kernel.FdRights) kernel.FdRights {
    return .{
        .inspect = parent.inspect,
        .dup = parent.dup,
        // The payload contains owner-specific VA/IOVA identity.
        .transfer = false,
        .close = parent.close,
        .query = parent.query,
        .derive_dma = parent.derive_dma,
        .cpu_read = parent.cpu_read,
        .cpu_write = parent.cpu_write,
        .dma_read = parent.dma_read,
        .dma_write = parent.dma_write,
    };
}

fn dmaDirectionRights(direction: kernel.CapsuleDmaDirection) kernel.FdRights {
    return switch (direction) {
        // dma_read means the device may read memory; dma_write means it may
        // write memory.
        .to_device => .{ .derive_dma = true, .dma_read = true },
        .from_device => .{ .derive_dma = true, .dma_write = true },
        .bidirectional => .{ .derive_dma = true, .dma_read = true, .dma_write = true },
    };
}

fn rightsForDmaMapping(parent: kernel.FdRights, direction: kernel.CapsuleDmaDirection) kernel.FdRights {
    return .{
        .inspect = parent.inspect,
        .dup = parent.dup,
        // The payload contains owner-specific VA/IOVA identity.
        .transfer = false,
        .close = parent.close,
        .query = parent.query,
        .cpu_read = parent.cpu_read,
        .cpu_write = parent.cpu_write,
        .dma_read = parent.dma_read and direction != .from_device,
        .dma_write = parent.dma_write and direction != .to_device,
    };
}

fn rightsForIrq(parent: kernel.FdRights) kernel.FdRights {
    return .{
        .inspect = parent.inspect,
        .dup = parent.dup,
        .transfer = parent.transfer,
        .close = parent.close,
        .wait = parent.irq_wait,
        .poll = parent.irq_wait,
        .read = parent.irq_wait,
        .query = parent.query,
        .irq_wait = parent.irq_wait,
        .irq_ack = parent.irq_ack,
    };
}

fn capsuleKindForPayload(payload: *const kernel.KernelObjectPayload) ?capsule_abi.CapsuleKind {
    return switch (payload.*) {
        .device => .device,
        .platform_device => .platform_device,
        .mmio_region => .mmio,
        .dma_buffer => .dma_buffer,
        .dma_mapping => .dma_mapping,
        .irq => .irq,
        else => null,
    };
}

fn writeFdSnapshot(h: anytype, state: *const kernel.KernelState, proc: kernel.PrincipalId, fd: kernel.Fd, out_va: u64, max_words: u64) u64 {
    if (max_words < @as(u64, @intCast(capsule_abi.snapshot_word_count))) return sc.syscall_err_invalid;
    const view = state.fdPayloadWithRightsConst(proc, fd, .{ .query = true }) orelse return sc.syscall_err_invalid;
    const kind = capsuleKindForPayload(view.payload) orelse return sc.syscall_err_invalid;
    var words: [capsule_abi.snapshot_word_count]u64 = [_]u64{0} ** capsule_abi.snapshot_word_count;
    words[capsule_abi.snapshot_fd_index] = fd;
    words[capsule_abi.snapshot_kind_index] = @intFromEnum(kind);
    words[capsule_abi.snapshot_rights_index] = kernel.fdRightsToBits(view.rights);
    words[capsule_abi.snapshot_owner_index] = @intFromEnum(proc);
    switch (view.payload.*) {
        .platform_device => |device| {
            words[capsule_abi.snapshot_device_index] = @intFromEnum(device.grant.resource);
            words[capsule_abi.snapshot_object_id_index] = device.grant.generation;
            const desc = platform_device.descriptorFor(device.grant) orelse return sc.syscall_err_invalid;
            words[capsule_abi.snapshot_index_index] = desc.kind;
            words[capsule_abi.snapshot_flags_index] = (desc.flags & ~capsule_abi.platform_flag_controller_write) |
                (if (view.rights.controller_write) capsule_abi.platform_flag_controller_write else @as(u64, 0)) |
                capsule_abi.snapshot_flag_platform_source;
        },
        .device => |device| {
            words[capsule_abi.snapshot_device_index] = device.device;
            const window = iommu.deviceIovaWindow(device.device);
            words[capsule_abi.snapshot_iova_index] = window.start;
            words[capsule_abi.snapshot_size_index] = window.size;
            words[capsule_abi.snapshot_index_index] =
                pci.interruptVectorBaseForResourceId(device.device) orelse 0;
            words[capsule_abi.snapshot_flags_index] = iommu.dmaSnapshotFlags(device.device);
        },
        .mmio_region => |mmio| {
            words[capsule_abi.snapshot_device_index] = mmio.device;
            words[capsule_abi.snapshot_object_id_index] = mmio.paddr;
            words[capsule_abi.snapshot_user_va_index] = mmio.user_va;
            words[capsule_abi.snapshot_size_index] = mmio.size;
            words[capsule_abi.snapshot_index_index] = mmio.bar_index;
            words[capsule_abi.snapshot_flags_index] = mmio.flags;
        },
        .dma_buffer => |dma| {
            words[capsule_abi.snapshot_device_index] = dma.device;
            words[capsule_abi.snapshot_user_va_index] = dma.user_va;
            words[capsule_abi.snapshot_iova_index] = dma.iova;
            words[capsule_abi.snapshot_size_index] = dma.size;
            words[capsule_abi.snapshot_flags_index] = @as(u64, dma.flags) | iommu.dmaSnapshotFlags(dma.device);
        },
        .dma_mapping => |mapping| {
            words[capsule_abi.snapshot_device_index] = mapping.device;
            words[capsule_abi.snapshot_user_va_index] = mapping.user_va;
            words[capsule_abi.snapshot_iova_index] = mapping.iova;
            words[capsule_abi.snapshot_size_index] = mapping.size;
            words[capsule_abi.snapshot_index_index] = mapping.page_count;
            words[capsule_abi.snapshot_flags_index] = @as(u64, mapping.flags) |
                (@as(u32, @intFromEnum(mapping.direction)) & 0x3) | iommu.dmaSnapshotFlags(mapping.device);
        },
        .irq => |irq| {
            words[capsule_abi.snapshot_device_index] = irq.source.resourceId();
            words[capsule_abi.snapshot_index_index] = irq.vector;
            words[capsule_abi.snapshot_flags_index] = @as(u64, irq.flags) |
                ((@as(u64, @intFromEnum(irq.kind)) & 0x3) << 16) |
                (if (irq.retired) capsule_abi.snapshot_flag_irq_retired else @as(u64, 0));
            if (irq.source == .platform) {
                words[capsule_abi.snapshot_object_id_index] = irq.source.platform.epoch;
                words[capsule_abi.snapshot_flags_index] |= capsule_abi.snapshot_flag_platform_source;
            }
        },
        else => {},
    }
    for (words, 0..) |word, index| {
        const offset = @as(u64, @intCast(index)) * @sizeOf(u64);
        if (!h.write_user_u64(proc, out_va + offset, word)) return sc.syscall_err_invalid;
    }
    return @as(u64, @intCast(capsule_abi.snapshot_word_count));
}

/// Called only at an outer syscall/lifecycle boundary with KernelState held
/// and no inner VM lock. Final VMO drop itself never reverses VM lock order.
pub fn drainDeviceMemoryRetirements(state: *kernel.KernelState) void {
    if (state.pending_device_retirements == 0) return;
    user_vm.lockAllVmTransactions();
    defer user_vm.unlockAllVmTransactions();
    while (state.nextDeviceMemoryRetirement()) |ref| {
        const slot = state.nativeVmoSlotConst(ref) orelse unreachable;
        const token = slot.backing.device.wc_lease_token;
        if (token != 0) {
            const range = state.deviceMemoryPhysicalBounds(ref) orelse unreachable;
            flushRemovedWcPhysicalRange(range.base, range.size);
            user_copy.releaseWcPhysicalWindowLease(token);
        }
        state.finishDeviceMemoryRetirement(ref) catch unreachable;
    }
}

fn exportDeviceMemoryVmo(h: anytype, state: *kernel.KernelState, proc: kernel.PrincipalId, frame: *TrapFrame, device: kernel.DmaDeviceId, bar_index: u32, flags: u64, bar: pci.BarInfo) u64 {
    if (frame.r9 != 0 or frame.rdx == 0 or frame.r10 == 0 or frame.r10 % 4096 != 0 or
        frame.r10 / 4096 > kernel.max_vmo_logical_pages or
        flags & capsule_abi.mmio_map_flag_replace_existing != 0)
        return sc.syscall_err_invalid;
    const count: usize = @intCast(frame.r10 / 4096);
    _ = std.math.add(u64, frame.rdx, @as(u64, @intCast(count)) * 8) catch return sc.syscall_err_invalid;
    const first = bar.start & ~@as(u64, 4095);
    const end = std.math.add(u64, bar.end() orelse return sc.syscall_err_invalid, 4096) catch return sc.syscall_err_invalid;
    const bar_bytes = (end & ~@as(u64, 4095)) - first;
    const kind = (flags & capsule_abi.mmio_map_cache_mask) >> capsule_abi.mmio_map_cache_shift;
    if (kind != @intFromEnum(capsule_abi.MmioCache.uc) and
        kind != @intFromEnum(capsule_abi.MmioCache.wc)) return sc.syscall_err_invalid;
    var scratch = state.beginInvocationStorage(h.free_list);
    defer scratch.rollback() catch @panic("invalid invocation storage rollback");
    const offsets = scratch.reserve(u64, count, .replaceable) catch return sc.syscall_err_alloc;
    if (!readDevicePageOffsets(h, proc, frame.rdx, bar, offsets)) return sc.syscall_err_invalid;
    const wc = kind == @intFromEnum(capsule_abi.MmioCache.wc);
    user_vm.lockAllVmTransactions();
    defer user_vm.unlockAllVmTransactions();
    const ref = state.createNativeDeviceMemoryBacking(.{
        .device = device,
        .bar_index = @intCast(bar_index),
        .cache = if (wc) .wc else .uc,
    }, first, bar_bytes, offsets, h.free_list) catch |err| return statusFromKernelError(err);
    var owned = true;
    defer if (owned) state.releaseNativeVmo(ref);
    const range = state.deviceMemoryPhysicalBounds(ref) orelse return sc.syscall_err_invalid;
    const cache = mmioCacheForRange(flags, range.base, range.size) catch |err| return mmioCacheErrorStatus(err);
    if (state.mmioPhysicalCacheConflict(range.base, range.size, wc)) return sc.syscall_err_invalid;
    var token: u64 = 0;
    defer if (token != 0) {
        flushRemovedWcPhysicalRange(range.base, range.size);
        user_copy.releaseWcPhysicalWindowLease(token);
    };
    if (wc) {
        token = user_copy.acquireWcPhysicalWindowLease(range.base, range.size) orelse return sc.syscall_err_alloc;
        flushRemovedWcPhysicalRange(range.base, range.size);
    }
    state.activateNativeDeviceMemory(ref, cache.patSlot(), token) catch return sc.syscall_err_invalid;
    token = 0;
    const object = state.createKernelObject(.vmo, .{ .vmo = ref }) catch |err| return statusFromKernelError(err);
    owned = false;
    const rights = kernel.FdRights{ .inspect = true, .dup = true, .transfer = true, .close = true, .revoke = true, .map_read = true, .map_write = flags & capsule_abi.mmio_map_flag_read_only == 0 };
    return state.installFd(proc, object, rights, .{ .cloexec = true }, first_dynamic_fd) catch |err| {
        if (state.kernelObjectSlot(object)) |slot| state.clearKernelObjectSlotWithFreeList(slot, h.free_list);
        return statusFromKernelError(err);
    };
}

/// K pins the FD, rights and claim generation through the single PIO operation.
/// A value return avoids consuming a keyboard byte before a failing copyout.
pub fn platformPortIo(state: *const kernel.KernelState, proc: kernel.PrincipalId, raw_fd: u64, port: u64, width: u64, writing: bool, value: u64) u64 {
    const invalid: u64 = if (writing) sc.syscall_err_invalid else @bitCast(-@as(i64, @intCast(sc.syscall_err_invalid)));
    const fd = u32Arg(raw_fd) orelse return invalid;
    const view = state.fdPayloadWithRightsConst(proc, fd, .{}) orelse return invalid;
    const grant = switch (view.payload.*) {
        .platform_device => |dev| blk: {
            if (if (writing) !view.rights.write else !view.rights.read) return invalid;
            break :blk dev.grant;
        },
        .device => |dev| {
            // CPU access rights do not authorize arbitrary ports: PCI proves
            // the global legacy resource and current decode for this owner.
            if (if (writing) !view.rights.cpu_write else !view.rights.cpu_read) return invalid;
            if (iommu.deviceQuarantined(dev.device)) return invalid;
            return if (pci.legacyVgaIo(dev.device, port, width, writing, value)) |byte| byte else invalid;
        },
        else => return invalid,
    };
    if (!platform_device.ioAllowed(grant, port, width, writing, view.rights.controller_write, value)) return invalid;
    if (writing) {
        platform_device.ioWrite(grant, @intCast(port), @intCast(value));
        return sc.syscall_ok;
    }
    return platform_device.ioRead(grant, @intCast(port));
}

pub fn dispatch(
    h: anytype,
    state: *kernel.KernelState,
    proc: kernel.PrincipalId,
    frame: *TrapFrame,
) ?u64 {
    return switch (frame.rax) {
        sc.syscall_capsule_query => blk: {
            const fd = u32Arg(frame.rdi) orelse break :blk sc.syscall_err_invalid;
            break :blk writeFdSnapshot(h, state, proc, fd, frame.rsi, frame.rdx);
        },
        sc.syscall_capsule_platform_enumerate => blk: {
            if (!state.isBootstrapOwner(proc)) break :blk sc.syscall_err_invalid;
            if (frame.rdi == std.math.maxInt(u64)) {
                if (!h.write_user_u64(proc, frame.rsi, platform_device.count())) break :blk sc.syscall_err_invalid;
                break :blk sc.syscall_ok;
            }
            if (frame.rdi > std.math.maxInt(usize) or frame.rdx < capsule_abi.platform_function_word_count) break :blk sc.syscall_err_invalid;
            const descriptor = platform_device.at(@intCast(frame.rdi)) orelse break :blk sc.syscall_err_invalid;
            if (!h.copy_bytes_to_user_va(proc, frame.rsi, std.mem.asBytes(&descriptor))) break :blk sc.syscall_err_invalid;
            break :blk capsule_abi.platform_function_word_count;
        },
        sc.syscall_capsule_platform_claim => blk: {
            if (!state.isBootstrapOwner(proc) or frame.rdi > std.math.maxInt(usize)) break :blk sc.syscall_err_invalid;
            const grant = platform_device.claim(@intCast(frame.rdi)) orelse break :blk sc.syscall_err_invalid;
            break :blk state.createPlatformDeviceFd(proc, grant, .{
                .inspect = true,
                .dup = true,
                .transfer = true,
                .set_flags = true,
                .close = true,
                .query = true,
                .read = true,
                .write = true,
                .controller_write = grant.resource != .gpio,
                .derive_mmio = grant.resource == .gpio,
                .mmio_map_read = grant.resource == .gpio,
                .mmio_map_write = grant.resource == .gpio,
                .config_read = grant.resource == .acpi_ec,
                .config_write = grant.resource == .acpi_ec,
                .derive_irq = platform_device.hasIrq(grant),
                .irq_wait = platform_device.hasIrq(grant),
                .irq_ack = platform_device.hasIrq(grant),
            }, .{}, first_dynamic_fd) catch |err| {
                platform_device.release(grant);
                break :blk statusFromKernelError(err);
            };
        },
        sc.syscall_capsule_io_read, sc.syscall_capsule_io_write => blk: {
            const writing = frame.rax == sc.syscall_capsule_io_write;
            break :blk platformPortIo(state, proc, frame.rdi, frame.rsi, frame.rdx, writing, frame.r10);
        },
        sc.syscall_capsule_derive_mmio => blk: {
            const device_fd = u32Arg(frame.rdi) orelse break :blk sc.syscall_err_invalid;
            const view = state.fdPayloadWithRightsConst(proc, device_fd, deviceRequired(.{ .derive_mmio = true })) orelse break :blk sc.syscall_err_invalid;
            const bar_index = u32Arg(frame.rsi) orelse break :blk sc.syscall_err_invalid;
            const flags = flagsArg(frame.r8, capsule_abi.mmio_map_known_flags_mask) orelse break :blk sc.syscall_err_invalid;
            const write = (flags & capsule_abi.mmio_map_flag_read_only) == 0;
            if (!view.rights.mmio_map_read or (write and !view.rights.mmio_map_write)) break :blk sc.syscall_err_invalid;
            var resource_id: u64 = undefined;
            const bar: pci.BarInfo = switch (view.payload.*) {
                .device => |dev| pci_bar: {
                    resource_id = dev.device;
                    if (iommu.deviceQuarantined(resource_id) or bar_index >= capsule_abi.pci_bar_count)
                        break :blk sc.syscall_err_invalid;
                    break :pci_bar pci.authorizedBarInfo(resource_id, @intCast(bar_index)) orelse break :blk sc.syscall_err_invalid;
                },
                .platform_device => |dev| gpio_window: {
                    if (dev.grant.resource != .gpio or !platform_device.valid(dev.grant) or
                        flags & ~(capsule_abi.mmio_map_flag_read_only | capsule_abi.mmio_map_flag_replace_existing |
                            (@as(u64, @intFromEnum(capsule_abi.MmioCache.uc_minus)) << capsule_abi.mmio_map_cache_shift)) != 0)
                        break :blk sc.syscall_err_invalid;
                    const w = pci.gpioWindow(bar_index) orelse break :blk sc.syscall_err_invalid;
                    resource_id = @intFromEnum(dev.grant.resource);
                    break :gpio_window .{ .start = w.start, .size = w.bytes, .flags = pci.bar_flag_mem };
                },
                else => break :blk sc.syscall_err_invalid,
            };
            if ((bar.flags & pci.bar_flag_mem) == 0) break :blk sc.syscall_err_invalid;
            if (flags & capsule_abi.mmio_map_flag_export_vmo != 0)
                break :blk exportDeviceMemoryVmo(h, state, proc, frame, resource_id, bar_index, flags, bar);
            // An absent address space is not a failed MMIO PTE publication.
            // Keep it distinct from a caller-supplied, non-virgin VA below.
            // Cache admission excludes live kernel borrows and user leases.
            // The global KernelState lock serializes descriptor publication;
            // taking VM locks in canonical order excludes concurrent faults.
            user_vm.lockAllVmTransactions();
            defer user_vm.unlockAllVmTransactions();
            const paddr = pci.barMappingPaddr(bar, frame.r9, frame.r10) orelse break :blk sc.syscall_err_invalid;
            // Cache-policy refusal is not a page-table mapping failure.
            // The old generic MAP result hid whether the requested mode was
            // unsafe or CPU cache evidence was absent from the sandbox log.
            const cache = mmioCacheForRange(flags, paddr, frame.r10) catch |err|
                break :blk mmioCacheErrorStatus(err);
            const requested_wc = ((flags & capsule_abi.mmio_map_cache_mask) >>
                capsule_abi.mmio_map_cache_shift) ==
                @intFromEnum(capsule_abi.MmioCache.wc);
            if (state.mmioPhysicalCacheConflict(paddr, frame.r10, requested_wc)) {
                if (requested_wc) kernel_log.writeFmt("mmio: WC refused live physical cache lease paddr=0x{x} bytes=0x{x}\n", .{ paddr, frame.r10 });
                break :blk sc.syscall_err_invalid;
            }
            var wc_window_token: u64 = 0;
            defer if (wc_window_token != 0) {
                flushRemovedWcPhysicalRange(paddr, frame.r10);
                user_copy.releaseWcPhysicalWindowLease(wc_window_token);
            };
            if (requested_wc) {
                wc_window_token = user_copy.acquireWcPhysicalWindowLease(paddr, frame.r10) orelse break :blk sc.syscall_err_alloc;
            }
            if (requested_wc) {
                // AMD APM Vol. 2 §7.8.7: retire every old alias and drain
                // caches before publishing an effective-WC user mapping.
                flushRemovedWcPhysicalRange(paddr, frame.r10);
                kernel_log.writeFmt("mmio: WC physical lease ready paddr=0x{x} bytes=0x{x} pat={s}\n", .{ paddr, frame.r10, @tagName(cache) });
            }
            if (flags & capsule_abi.mmio_map_flag_replace_existing != 0) {
                // Only a virgin reservation may carry an MMIO overlay. Leave
                // its VMA/backing intact through publication and last-close.
                if (frame.r10 > std.math.maxInt(usize) or
                    !state.userRangeIsUnbackedMmioReservation(proc, frame.rdx, frame.r10))
                {
                    if (requested_wc) kernel_log.writeFmt("mmio: WC refused reservation validation proc=0x{x} va=0x{x} bytes=0x{x}\n", .{ @intFromEnum(proc), frame.rdx, frame.r10 });
                    break :blk sc.syscall_err_invalid;
                }
                // The global KernelState lock makes this staged FD invisible
                // to other syscalls. user_va=0 makes failed admission cleanup
                // inert; there must be no lock drop until publication ends.
                const fd = state.createMmioRegionFd(proc, .{
                    .device = resource_id,
                    .bar_index = bar_index,
                    .paddr = paddr,
                    .user_va = 0,
                    .size = frame.r10,
                    .flags = flags,
                }, rightsForMmio(view.rights, write), .{}, first_dynamic_fd) catch |err|
                    break :blk statusFromKernelError(err);
                if (!user_vm.mapUserMmioOverlayWithCache(proc, frame.rdx, paddr, @intCast(frame.r10), .{
                    .read = true,
                    .write = write,
                    .exec = false,
                }, cache)) {
                    state.closeFd(proc, fd) catch unreachable;
                    break :blk sc.syscall_err_map;
                }
                state.publishMmioOverlayAddress(proc, fd, frame.rdx, wc_window_token);
                wc_window_token = 0;
                break :blk fd;
            }
            if (!mapPciBarIntoUser(state, proc, frame.rdx, frame.r10, flags, bar, frame.r9)) break :blk sc.syscall_err_map;
            const fd = state.createMmioRegionFd(proc, .{
                .device = resource_id,
                .bar_index = bar_index,
                .paddr = paddr,
                .user_va = frame.rdx,
                .size = frame.r10,
                .flags = flags,
            }, rightsForMmio(view.rights, write), .{}, first_dynamic_fd) catch |err| {
                // installFd failure already runs the MMIO destructor; object
                // allocation/validation failure has no destructor yet.  The
                // encompassing VM transaction makes this idempotent cleanup
                // race-free in both cases.
                _ = user_vm.unmapUserLinearRegion(proc, frame.rdx, @intCast(frame.r10));
                break :blk statusFromKernelError(err);
            };
            const published = state.fdPayloadWithRights(proc, fd, .{}) orelse unreachable;
            published.payload.mmio_region.wc_window_lease_token = wc_window_token;
            wc_window_token = 0;
            break :blk fd;
        },
        sc.syscall_capsule_dma_set_enabled => blk: {
            const device_fd = u32Arg(frame.rdi) orelse break :blk sc.syscall_err_invalid;
            if (frame.rsi > 1) break :blk sc.syscall_err_invalid;
            const device = requireDeviceFd(state, proc, device_fd, deviceRequired(.{
                .derive_dma = true,
                .bus_master = true,
            })) orelse break :blk sc.syscall_err_invalid;
            iommu.setDeviceDmaEnabled(device.device, frame.rsi != 0) catch |err|
                break :blk switch (err) {
                    error.Unsupported, error.NoDevice => sc.syscall_err_invalid,
                    error.Quarantined, error.DrainFailed => sc.syscall_err_map,
                };
            break :blk sc.syscall_ok;
        },
        sc.syscall_capsule_derive_dma_buffer => blk: {
            const device_fd: kernel.Fd = @intCast(frame.rdi);
            // A buffer FD publishes an IOVA that callers may use in either
            // direction without another direction-bearing syscall.
            const view = state.fdPayloadWithRightsConst(proc, device_fd, deviceRequired(.{
                .derive_dma = true,
                .dma_read = true,
                .dma_write = true,
            })) orelse break :blk sc.syscall_err_invalid;
            const device = switch (view.payload.*) {
                .device => |dev| dev,
                else => break :blk sc.syscall_err_invalid,
            };
            const flags = flagsArg(frame.r8, capsule_abi.dma_buffer_known_flags_mask) orelse break :blk sc.syscall_err_invalid;
            var scratch = state.beginInvocationStorage(h.free_list);
            defer scratch.rollback() catch @panic("invalid invocation storage rollback");
            const resolved = resolveUserDmaPages(
                state,
                h.free_list,
                &scratch,
                proc,
                frame.rsi,
                frame.r10,
                true,
                null,
                // A bidirectional DMA buffer is the range's published DMA
                // allocation. It must remain exclusive of every other pin.
                false,
            ) orelse break :blk sc.syscall_err_invalid;
            const iova = mapResolvedDmaPages(
                proc,
                device.device,
                frame.rdx,
                resolved,
                true,
                true,
            ) catch |err| break :blk switch (err) {
                DmaPolicyError.Invalid => sc.syscall_err_invalid,
                DmaPolicyError.Map => sc.syscall_err_map,
            };
            break :blk state.createDmaBufferFd(proc, .{
                .device = device.device,
                .user_va = frame.rsi,
                .iova = iova,
                .size = frame.r10,
                .flags = flags,
            }, rightsForDma(view.rights), .{}, first_dynamic_fd) catch |err| {
                releaseDeviceIova(device.device, iova, frame.r10);
                break :blk statusFromKernelError(err);
            };
        },
        sc.syscall_capsule_derive_dma_mapping => blk: {
            const device_fd: kernel.Fd = @intCast(frame.rdi);
            const view = state.fdPayloadWithRightsConst(proc, device_fd, deviceRequired(.{ .derive_dma = true })) orelse break :blk sc.syscall_err_invalid;
            const device = switch (view.payload.*) {
                .device => |dev| dev,
                else => break :blk sc.syscall_err_invalid,
            };
            const direction = parseDmaDirection(frame.r8) orelse break :blk sc.syscall_err_invalid;
            if (!kernel.isFdRightsSubset(dmaDirectionRights(direction), view.rights)) {
                break :blk sc.syscall_err_invalid;
            }
            const flags = flagsArg(frame.r9, capsule_abi.dma_mapping_known_flags_mask) orelse break :blk sc.syscall_err_invalid;
            var scratch = state.beginInvocationStorage(h.free_list);
            defer scratch.rollback() catch @panic("invalid invocation storage rollback");
            const resolved = resolveUserDmaPages(
                state,
                h.free_list,
                &scratch,
                proc,
                frame.rsi,
                frame.r10,
                direction != .to_device,
                null,
                // Streaming mappings may share resolved pages. With translation,
                // each derive owns an independent IOVA; in pass-through mode
                // close does not tear down translation for either alias.
                true,
            ) orelse break :blk sc.syscall_err_invalid;
            const iova = mapResolvedDmaPages(
                proc,
                device.device,
                frame.rdx,
                resolved,
                direction != .from_device,
                direction != .to_device,
            ) catch |err| break :blk switch (err) {
                DmaPolicyError.Invalid => sc.syscall_err_invalid,
                DmaPolicyError.Map => sc.syscall_err_map,
            };
            break :blk state.createDmaMappingFd(proc, .{
                .device = device.device,
                .user_va = frame.rsi,
                .iova = iova,
                .size = frame.r10,
                .direction = direction,
                .flags = flags,
            }, rightsForDmaMapping(view.rights, direction), .{}, first_dynamic_fd) catch |err| {
                releaseDeviceIova(device.device, iova, frame.r10);
                break :blk statusFromKernelError(err);
            };
        },
        sc.syscall_capsule_derive_dma_mapping_pages => blk: {
            const device_fd_u32 = u32Arg(frame.rdi) orelse break :blk sc.syscall_err_invalid;
            const view = state.fdPayloadWithRightsConst(
                proc,
                @intCast(device_fd_u32),
                deviceRequired(.{ .derive_dma = true }),
            ) orelse break :blk sc.syscall_err_invalid;
            const device = switch (view.payload.*) {
                .device => |dev| dev,
                else => break :blk sc.syscall_err_invalid,
            };
            const layout = capsule_abi.dmaMappingPagesLayout(frame.rsi, frame.rdx) orelse
                break :blk sc.syscall_err_invalid;
            const direction = parseDmaDirection(frame.r10) orelse break :blk sc.syscall_err_invalid;
            if (!kernel.isFdRightsSubset(dmaDirectionRights(direction), view.rights)) {
                break :blk sc.syscall_err_invalid;
            }
            if (frame.r8 == 0 or frame.r9 < @as(u64, @intCast(layout.page_count)))
                break :blk sc.syscall_err_invalid;
            const output_end, const output_overflow = @addWithOverflow(frame.r8, layout.output_size_bytes);
            if (output_overflow != 0 or
                !user_vm.isUserCanonicalVa(frame.rsi) or
                !user_vm.isUserCanonicalVa(layout.end_va_exclusive - 1) or
                !user_vm.isUserCanonicalVa(frame.r8) or
                !user_vm.isUserCanonicalVa(output_end - 1))
            {
                break :blk sc.syscall_err_invalid;
            }
            const input_page_span: u64 = @as(u64, @intCast(layout.page_count)) * page_size;
            const overlaps = capsule_abi.dmaMappingPagesOutputOverlapsInput(layout, frame.r8) orelse
                break :blk sc.syscall_err_invalid;
            if (overlaps) break :blk sc.syscall_err_invalid;

            const free_fd_count = state.fdFreeCountFrom(proc, first_dynamic_fd) catch |err|
                break :blk statusFromKernelError(err);
            if (free_fd_count == 0) break :blk sc.syscall_err_alloc;

            if (!user_vm.lockAddressSpace(proc)) break :blk sc.syscall_err_invalid;
            defer user_vm.unlockAddressSpace(proc);
            if (state.rangeOverlapsPinnedUserObject(
                proc,
                layout.first_page_va,
                input_page_span,
            )) break :blk sc.syscall_err_invalid;

            const device_writes = direction != .to_device;
            var page_addresses: [capsule_abi.dma_mapping_pages_max_pages]u64 = undefined;
            var page_index: usize = 0;
            while (page_index < layout.page_count) : (page_index += 1) {
                const page_delta: u64 = @as(u64, @intCast(page_index)) * page_size;
                const page_va, const page_overflow = @addWithOverflow(layout.first_page_va, page_delta);
                if (page_overflow != 0) break :blk sc.syscall_err_invalid;
                const page_paddr = resolveDmaPageWithAddressSpaceLocked(
                    state,
                    h.free_list,
                    proc,
                    page_va,
                    device_writes,
                ) orelse break :blk sc.syscall_err_invalid;
                page_addresses[page_index] = page_paddr;
            }

            var mapping_iova: u64 = undefined;
            if (iommu.isActive()) {
                // Scatter-page derivation is a first-class IOMMU mapping: one
                // contiguous IOVA allocation covers every resolved page and
                // is owned by the returned mapping capability.
                const iova_base = iommu.allocIova(device.device, layout.page_count) orelse break :blk sc.syscall_err_map;
                if (!iommu.mapPages(
                    device.device,
                    iova_base,
                    page_addresses[0..layout.page_count],
                    direction != .from_device,
                    direction != .to_device,
                )) {
                    iommu.freeIova(device.device, iova_base, layout.page_count);
                    break :blk sc.syscall_err_map;
                }
                mapping_iova = iova_base.toInt() + layout.first_page_offset;
                page_index = 0;
                while (page_index < layout.page_count) : (page_index += 1) {
                    page_addresses[page_index] = iova_base.toInt() + @as(u64, @intCast(page_index)) * page_size;
                }
                page_addresses[0] += layout.first_page_offset;
            } else {
                const first_dma, const dma_overflow = @addWithOverflow(page_addresses[0], layout.first_page_offset);
                if (dma_overflow != 0) break :blk sc.syscall_err_invalid;
                mapping_iova = first_dma;
                page_addresses[0] = first_dma;
            }

            // Like the existing DMA mapping ABI, the caller must keep the
            // userspace range mapped and unchanged until this FD is closed.
            // This capability deliberately records that lifetime contract;
            // extending it with VMO/COW page pins is a separate design.
            page_addresses[0] &= ~@as(u64, 4095);
            const mapping_fd = state.createDmaMappingFdWithBacking(proc, .{
                .device = device.device,
                .user_va = frame.rsi,
                .iova = mapping_iova,
                .size = frame.rdx,
                .page_count = @intCast(layout.page_count),
                .direction = direction,
                .flags = 0,
            }, rightsForDmaMapping(view.rights, direction), .{}, first_dynamic_fd, page_addresses[0..layout.page_count]) catch |err| {
                releaseDeviceIova(device.device, mapping_iova, frame.rdx);
                break :blk statusFromKernelError(err);
            };

            page_addresses[0] += layout.first_page_offset;
            const output = std.mem.sliceAsBytes(page_addresses[0..layout.page_count]);
            if (!h.copy_bytes_to_user_va(proc, frame.r8, output)) {
                state.closeFdWithFreeList(proc, mapping_fd, h.free_list) catch {};
                break :blk sc.syscall_err_invalid;
            }
            break :blk mapping_fd;
        },
        sc.syscall_capsule_derive_dma_mapping_from_buffer => blk: {
            const buffer_fd: kernel.Fd = @intCast(frame.rdi);
            const buffer_entry = state.fdEntryConst(proc, buffer_fd) orelse break :blk sc.syscall_err_invalid;
            const buffer = state.dmaBufferObjectForFd(proc, buffer_fd, .{ .derive_dma = true }) orelse break :blk sc.syscall_err_invalid;
            const direction = parseDmaDirection(frame.r10) orelse break :blk sc.syscall_err_invalid;
            if (!kernel.isFdRightsSubset(dmaDirectionRights(direction), buffer_entry.rights)) {
                break :blk sc.syscall_err_invalid;
            }
            const flags = flagsArg(frame.r8, capsule_abi.dma_mapping_known_flags_mask) orelse break :blk sc.syscall_err_invalid;
            if (frame.rdx == 0 or frame.rdx > buffer.size) break :blk sc.syscall_err_invalid;
            var scratch = state.beginInvocationStorage(h.free_list);
            defer scratch.rollback() catch @panic("invalid invocation storage rollback");
            const resolved = resolveUserDmaPages(
                state,
                h.free_list,
                &scratch,
                proc,
                buffer.user_va,
                frame.rdx,
                direction != .to_device,
                buffer_entry.object,
                // Re-derivation may overlap its source buffer (excluded
                // above), but no unrelated pinned object or mapping.
                false,
            ) orelse break :blk sc.syscall_err_invalid;
            const iova = mapResolvedDmaPages(
                proc,
                buffer.device,
                frame.rsi,
                resolved,
                direction != .from_device,
                direction != .to_device,
            ) catch |err| break :blk switch (err) {
                DmaPolicyError.Invalid => sc.syscall_err_invalid,
                DmaPolicyError.Map => sc.syscall_err_map,
            };
            break :blk state.createDmaMappingFd(proc, .{
                .device = buffer.device,
                .user_va = buffer.user_va,
                .iova = iova,
                .size = frame.rdx,
                .direction = direction,
                .flags = flags,
            }, rightsForDmaMapping(buffer_entry.rights, direction), .{}, first_dynamic_fd) catch |err| {
                releaseDeviceIova(buffer.device, iova, frame.rdx);
                break :blk statusFromKernelError(err);
            };
        },
        sc.syscall_capsule_derive_irq => blk: {
            const device_fd: kernel.Fd = @intCast(frame.rdi);
            const view = state.fdPayloadWithRightsConst(proc, device_fd, deviceRequired(.{ .derive_irq = true })) orelse break :blk sc.syscall_err_invalid;
            if (view.payload.* == .platform_device) {
                if (frame.rsi != @intFromEnum(kernel.CapsuleIrqKind.auto) or frame.rdx != 0 or frame.r10 != 0) break :blk sc.syscall_err_invalid;
                const grant = platform_device.acquireIrq(view.payload.platform_device.grant) orelse break :blk sc.syscall_err_not_ready;
                // No hardware unmask before publication. Userland's irq_chip
                // enables the route only after its handler/worker is ready.
                break :blk state.createIrqFd(proc, .{
                    .source = .{ .platform = grant },
                    .vector = @intCast(platform_device.descriptorFor(grant.device).?.gsi),
                }, rightsForIrq(view.rights), .{}, first_dynamic_fd) catch |err| {
                    platform_device.closeIrq(grant);
                    break :blk statusFromKernelError(err);
                };
            }
            const device = switch (view.payload.*) {
                .device => |dev| dev,
                else => break :blk sc.syscall_err_invalid,
            };
            const kind = parseIrqKind(frame.rsi) orelse break :blk sc.syscall_err_invalid;
            const vector = u32Arg(frame.rdx) orelse break :blk sc.syscall_err_invalid;
            const flags = flagsArg(frame.r10, capsule_abi.irq_known_flags_mask) orelse break :blk sc.syscall_err_invalid;
            switch (kind) {
                .auto => if (vector != 0) break :blk sc.syscall_err_invalid,
                .msi, .msix => if (vector >= pci.interrupt_vectors_per_device)
                    break :blk sc.syscall_err_invalid,
                .intx => if (vector != 0 or flags != 0) break :blk sc.syscall_err_invalid,
            }
            if (!pci.ensureInterruptRoute(device.device))
                break :blk sc.syscall_err_not_ready;
            const was_unmasked = pci.acquireInterruptRoute(device.device, @intFromEnum(kind), vector) catch |err|
                break :blk switch (err) {
                    error.Busy, error.NotReady => sc.syscall_err_not_ready,
                    error.Invalid, error.Unsupported => sc.syscall_err_invalid,
                };
            const irq_fd = state.createIrqFd(proc, .{
                .source = .{ .pci = device.device },
                .kind = kind,
                .vector = vector,
                .flags = flags,
            }, rightsForIrq(view.rights), .{}, first_dynamic_fd) catch |err| {
                _ = pci.releaseInterruptRoute(device.device, @intFromEnum(kind), vector);
                break :blk statusFromKernelError(err);
            };
            if (!pci.restoreInterruptRouteMask(device.device, @intFromEnum(kind), vector, was_unmasked)) {
                state.closeFdWithFreeList(proc, irq_fd, h.free_list) catch {};
                break :blk sc.syscall_err_not_ready;
            }
            break :blk irq_fd;
        },
        sc.syscall_capsule_irq_route => blk: {
            const fd = u32Arg(frame.rdi) orelse break :blk sc.syscall_err_invalid;
            const irq = state.irqObjectForFd(proc, fd, .{ .query = true }) orelse
                break :blk sc.syscall_err_invalid;
            if (irq.retired) break :blk sc.syscall_err_closed;
            if (irq.source == .platform) {
                if (!platform_device.irqValid(irq.source.platform) or frame.rdx < capsule_abi.irq_route_word_count) break :blk sc.syscall_err_invalid;
                const words = [_]u64{ 0, 0, irq.vector };
                if (!h.copy_bytes_to_user_va(proc, frame.rsi, std.mem.asBytes(&words))) break :blk sc.syscall_err_invalid;
                break :blk capsule_abi.irq_route_word_count;
            }
            const device = irq.source.pci;
            if (irq.kind == .intx) break :blk sc.syscall_err_invalid; // Wired FDs have no MSI message.
            if (!pci.interruptRouteLeased(device, @intFromEnum(irq.kind), irq.vector) or
                frame.rdx < capsule_abi.irq_route_word_count) break :blk sc.syscall_err_invalid;
            const bsp = smp.cpuInfo(0) orelse break :blk sc.syscall_err_not_ready;
            const apic_id = bsp.lapic_id orelse break :blk sc.syscall_err_not_ready;
            const vector = @as(u64, pci.interruptVectorBaseForResourceId(device).?) + irq.vector;
            const words = [_]u64{ 0xfee00000 | (@as(u64, apic_id) << 12), vector, vector };
            if (!h.copy_bytes_to_user_va(proc, frame.rsi, std.mem.asBytes(&words)))
                break :blk sc.syscall_err_invalid;
            break :blk capsule_abi.irq_route_word_count;
        },
        sc.syscall_capsule_irq_set_mask => blk: {
            const fd = u32Arg(frame.rdi) orelse break :blk sc.syscall_err_invalid;
            if (frame.rsi > 1) break :blk sc.syscall_err_invalid;
            const irq = state.irqObjectForFd(proc, fd, .{ .irq_ack = true }) orelse break :blk sc.syscall_err_invalid;
            if (irq.retired) break :blk sc.syscall_err_closed;
            if (irq.source == .pci and irq.kind == .intx) {
                break :blk if (platform_device.maskWired(irq.source.pci, frame.rsi != 0, frame.rdx))
                    sc.syscall_ok else sc.syscall_err_not_ready;
            }
            if (irq.source != .platform) break :blk sc.syscall_err_invalid;
            const source = irq.source.platform;
            const applied = if (source.device.resource != .i8042 and frame.rsi == 0)
                platform_device.rearmLevel(source, frame.rdx)
            else
                platform_device.setMask(source, frame.rsi != 0);
            if (!applied) break :blk sc.syscall_err_not_ready;
            break :blk sc.syscall_ok;
        },
        sc.syscall_capsule_irq_quiesce, sc.syscall_capsule_irq_retire => blk: {
            const fd = u32Arg(frame.rdi) orelse break :blk sc.syscall_err_invalid;
            const view = state.fdPayloadWithRights(proc, fd, .{ .irq_ack = true }) orelse
                break :blk sc.syscall_err_invalid;
            const irq = switch (view.payload.*) {
                .irq => |*value| value,
                else => break :blk sc.syscall_err_invalid,
            };
            if (irq.retired) break :blk sc.syscall_err_closed;
            if (irq.source == .platform) {
                if (!platform_device.quiesce(irq.source.platform)) break :blk sc.syscall_err_not_ready;
            } else pci.quiesceInterruptRoute(irq.source.pci, @intFromEnum(irq.kind), irq.vector) catch |err|
                break :blk switch (err) {
                    error.Invalid, error.Unsupported => sc.syscall_err_invalid,
                    error.Busy, error.NotReady => sc.syscall_err_not_ready,
                };
            const object = state.fdEntryConst(proc, fd).?.object;
            const publication = state.irqPublishSlotForRef(object).?;
            const count = @atomicLoad(u64, &publication.event_count, .acquire);
            @atomicStore(u64, &publication.observed_count, count, .release);
            if (frame.rax == sc.syscall_capsule_irq_retire) {
                // All potentially failing hardware work precedes this commit.
                // Old aliases must become terminal before a new owner can
                // acquire the vector, and their destructors become inert.
                state.unpublishIrqObject(object);
                irq.retired = true;
                switch (irq.source) {
                    .pci => |device| pci.commitInterruptRouteRetirement(device, @intFromEnum(irq.kind), irq.vector),
                    .platform => |grant| platform_device.commitRetirement(grant),
                }
                fd_syscalls.wakeRetiredIrqWaiters(h, state);
            }
            break :blk sc.syscall_ok;
        },
        sc.syscall_capsule_irq_poll => blk: {
            const fd = u32Arg(frame.rdi) orelse break :blk sc.syscall_err_invalid;
            const irq = state.irqObjectForFd(proc, fd, .{ .irq_wait = true }) orelse
                break :blk sc.syscall_err_invalid;
            if (irq.retired) break :blk sc.syscall_err_closed;
            const count = state.irqEventCountForFd(proc, @intCast(frame.rdi), .{ .irq_wait = true }) orelse break :blk sc.syscall_err_invalid;
            const max_words = frame.r10;
            const flags = u32Arg(frame.r8) orelse break :blk sc.syscall_err_invalid;
            if (flags != 0 or max_words < 1) break :blk sc.syscall_err_invalid;
            if (count != frame.rsi) {
                if (!h.write_user_u64(proc, frame.rdx, count)) break :blk sc.syscall_err_invalid;
                if (!state.acknowledgeIrqEventCountForFd(proc, @intCast(frame.rdi), count)) break :blk sc.syscall_err_invalid;
                break :blk 1;
            }
            break :blk sc.syscall_err_not_ready;
        },
        sc.syscall_capsule_pci_enumerate => blk: {
            if (!state.isBootstrapOwner(proc)) break :blk sc.syscall_err_invalid;
            if (frame.rdi == std.math.maxInt(u64)) {
                if (!h.write_user_u64(proc, frame.rsi, @intCast(pci.bootFunctionCount())))
                    break :blk sc.syscall_err_invalid;
                break :blk sc.syscall_ok;
            }
            if (frame.rdi > std.math.maxInt(usize)) break :blk sc.syscall_err_invalid;
            const function = pci.bootFunctionAt(@intCast(frame.rdi)) orelse break :blk sc.syscall_err_invalid;
            if (frame.rdx < capsule_abi.pci_function_word_count) break :blk sc.syscall_err_invalid;
            const words = [_]u64{
                function.resource_id,  function.vendor_id,  function.device_id,
                function.subsystem_id, function.class_code, function.bus,
                function.device,       function.function,
            };
            for (words, 0..) |word, index| {
                const out_va = std.math.add(u64, frame.rsi, @as(u64, @intCast(index * 8))) catch
                    break :blk sc.syscall_err_invalid;
                if (!h.write_user_u64(proc, out_va, word))
                    break :blk sc.syscall_err_invalid;
            }
            break :blk capsule_abi.pci_function_word_count;
        },
        sc.syscall_capsule_pci_claim => blk: {
            if (!state.isBootstrapOwner(proc) or frame.rdi > std.math.maxInt(usize))
                break :blk sc.syscall_err_invalid;
            const index: usize = @intCast(frame.rdi);
            const function = pci.bootFunctionAt(index) orelse break :blk sc.syscall_err_invalid;
            if (pci.bootFunctionClaimed(index)) break :blk sc.syscall_err_invalid;
            // Only the bootstrap owner interprets host-bridge AML; ordinary
            // device FDs cannot add physical ranges to the immutable catalog.
            if (frame.rsi != 0) {
                if (frame.rsi > 5 or !pci.prepareClaimWindow(index, @intCast(frame.rsi - 1), frame.rdx, frame.r10))
                    break :blk sc.syscall_err_invalid;
            }
            const fd = state.createDeviceFd(proc, function.resource_id, bootPciClaimRights(function.class_code), .{}, first_dynamic_fd) catch |err|
                break :blk statusFromKernelError(err);
            pci.markBootFunctionClaimed(index);
            break :blk fd;
        },
        sc.syscall_capsule_pci_config_read => blk: {
            const device = requireDeviceFd(state, proc, @intCast(frame.rdi), deviceRequired(.{ .config_read = true })) orelse break :blk sc.syscall_err_invalid;
            const offset = u32Arg(frame.rsi) orelse break :blk sc.syscall_err_invalid;
            const len = u32Arg(frame.r10) orelse break :blk sc.syscall_err_invalid;
            const value = pci.readDeviceConfig(device.device, offset, len) orelse break :blk sc.syscall_err_invalid;
            var bytes: [4]u8 = undefined;
            std.mem.writeInt(u32, &bytes, value, .little);
            const len_usize: usize = @intCast(len);
            if (!h.copy_bytes_to_user_va(proc, frame.rdx, bytes[0..len_usize])) break :blk sc.syscall_err_invalid;
            break :blk sc.syscall_ok;
        },
        sc.syscall_capsule_pci_config_write => blk: {
            const device = requireDeviceFd(state, proc, @intCast(frame.rdi), deviceRequired(.{ .config_write = true })) orelse break :blk sc.syscall_err_invalid;
            // A failed IOMMU drain is terminal for this device ownership.
            // Do not let config writes re-enable a quarantined bus master.
            if (iommu.deviceQuarantined(device.device)) break :blk sc.syscall_err_invalid;
            const offset = u32Arg(frame.rsi) orelse break :blk sc.syscall_err_invalid;
            const len = u32Arg(frame.r10) orelse break :blk sc.syscall_err_invalid;
            const loc = pci.locationFromResourceId(device.device) orelse break :blk sc.syscall_err_invalid;
            if (!pci.configAccessValid(loc, offset, len)) break :blk sc.syscall_err_invalid;
            var bytes: [4]u8 = .{ 0, 0, 0, 0 };
            const len_usize: usize = @intCast(len);
            if (!h.copy_user_bytes_from_va(proc, frame.rdx, bytes[0..len_usize])) break :blk sc.syscall_err_invalid;
            if (!pci.writeDeviceConfig(device.device, offset, len, std.mem.readInt(u32, &bytes, .little)))
                break :blk sc.syscall_err_invalid;
            break :blk sc.syscall_ok;
        },
        sc.syscall_capsule_pci_bar_info => blk: {
            const device = requireDeviceFd(state, proc, @intCast(frame.rdi), deviceRequired(.{})) orelse break :blk sc.syscall_err_invalid;
            const bar_index = u32Arg(frame.rsi) orelse break :blk sc.syscall_err_invalid;
            if (bar_index >= capsule_abi.pci_bar_count) break :blk sc.syscall_err_invalid;
            const info = pci.authorizedBarInfo(device.device, @intCast(bar_index)) orelse break :blk sc.syscall_err_invalid;
            if (!writePciBarInfo(h, proc, frame.rdx, frame.r10, info)) break :blk sc.syscall_err_invalid;
            break :blk @as(u64, @intCast(capsule_abi.bar_info_word_count));
        },
        sc.syscall_capsule_dma_pool_create => blk: {
            if (flagsArg(frame.r10, capsule_abi.dma_pool_known_flags_mask) == null)
                break :blk sc.syscall_err_invalid;
            var rights = kernel.fdRightsFromBits(frame.rsi);
            if (kernel.fdRightsToBits(rights) == 0) {
                rights = .{
                    .inspect = true,
                    .dup = true,
                    .transfer = true,
                    .close = true,
                    .map_read = true,
                    .map_write = true,
                    .revoke = true,
                };
            }
            break :blk state.createContiguousVmoFdWithPages(
                proc,
                frame.rdi,
                rights,
                kernel.fdFlagsFromBits(@truncate(frame.rdx)),
                first_dynamic_fd,
                h.free_list,
            ) catch |err| statusFromKernelError(err);
        },
        else => null,
    };
}

fn readDevicePageOffsets(h: anytype, proc: kernel.PrincipalId, user_va: u64, bar: pci.BarInfo, offsets: []u64) bool {
    const bytes = std.math.mul(u64, offsets.len, 8) catch return false;
    _ = std.math.add(u64, user_va, bytes) catch return false;
    // Copy each untrusted offset once. Validation and backing creation consume
    // this same immutable snapshot, never a second user-memory read.
    for (offsets, 0..) |*offset, index| {
        offset.* = h.read_user_u64(proc, user_va + @as(u64, @intCast(index)) * 8) orelse return false;
        _ = pci.barMappingPaddr(bar, offset.*, 4096) orelse return false;
    }
    return true;
}

test "MMIO capsule offsets are copied once into invocation workspace with late rejection" {
    const owned = @import("../memory/owned_storage.zig");
    const Fake = struct {
        calls: usize = 0,
        bad: ?usize = null,
        fail: ?usize = null,
        fn read_user_u64(self: *@This(), _: kernel.PrincipalId, va: u64) ?u64 {
            const i: usize = @intCast((va - 0x1000) / 8);
            std.debug.assert(i == self.calls); // a second read is not a snapshot
            self.calls += 1;
            if (self.fail == i) return null;
            return i * 4096 + @as(u64, if (self.bad == i) 1 else 0);
        }
    };
    var backend = owned.TestAllocator{};
    defer backend.deinit();
    var owner = owned.Owner{};
    for ([_]usize{ 511, 512, 513, 131072, 131073 }) |count| {
        var scratch = owned.Transaction.init(&owner, backend.interface());
        defer scratch.rollback() catch unreachable;
        const offsets = try scratch.reserve(u64, count, .replaceable);
        const bar = pci.BarInfo{ .start = 0x80000000, .size = count * 4096, .flags = pci.bar_flag_mem };
        for (0..3) |mode| {
            var h = Fake{};
            if (mode == 1) h.bad = count - 1;
            if (mode == 2) h.fail = count - 1;
            try std.testing.expectEqual(mode == 0, readDevicePageOffsets(&h, kernel.processPrincipalFromIndex(0).?, 0x1000, bar, offsets));
            try std.testing.expectEqual(count, h.calls);
            if (mode == 0) try std.testing.expectEqual(@as(u64, (count - 1) * 4096), offsets[count - 1]);
        }
    }
}
