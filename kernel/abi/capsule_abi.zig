const std = @import("std");

pub const syscall_capsule_first: u64 = 92;
pub const syscall_capsule_query: u64 = 92;
pub const syscall_capsule_platform_enumerate: u64 = 93;
pub const syscall_capsule_platform_claim: u64 = 94;
// IO_READ returns an unsigned byte or a NEGATIVE status, so a destructive
// port read never precedes a potentially failing user-memory copyout.
// Platform FDs use READ/WRITE; PCI FDs use CPU_READ/CPU_WRITE and only the
// kernel-verified singleton root VGA legacy resource, with byte-width access.
pub const syscall_capsule_io_read: u64 = 95;
pub const syscall_capsule_io_write: u64 = 96;
pub const syscall_capsule_derive_mmio: u64 = 97;
pub const syscall_capsule_derive_dma_buffer: u64 = 98;
pub const syscall_capsule_derive_dma_mapping: u64 = 99;
pub const syscall_capsule_derive_dma_mapping_pages: u64 = 100;
pub const syscall_capsule_derive_dma_mapping_from_buffer: u64 = 101;
pub const syscall_capsule_dma_set_enabled: u64 = 102;
pub const syscall_capsule_derive_irq: u64 = 103;
pub const syscall_capsule_irq_route: u64 = 104;
pub const syscall_capsule_irq_set_mask: u64 = 105;
pub const syscall_capsule_irq_poll: u64 = 106;
pub const syscall_capsule_irq_quiesce: u64 = 107;
pub const syscall_capsule_irq_retire: u64 = 108;
pub const syscall_capsule_pci_enumerate: u64 = 109;
pub const syscall_capsule_pci_claim: u64 = 110;
pub const syscall_capsule_pci_config_read: u64 = 111;
pub const syscall_capsule_pci_config_write: u64 = 112;
pub const syscall_capsule_pci_bar_info: u64 = 113;
pub const syscall_capsule_dma_pool_create: u64 = 114;
pub const syscall_capsule_last: u64 = syscall_capsule_dma_pool_create;
pub const syscall_capsule_count: usize = @intCast(syscall_capsule_last - syscall_capsule_first + 1);

pub fn isCapsuleSyscall(nr: u64) bool {
    return nr >= syscall_capsule_first and nr <= syscall_capsule_last;
}

pub const CapsuleKind = enum(u8) {
    device = 2,
    platform_device = 3,
    mmio = 4,
    dma_buffer = 5,
    dma_mapping = 6,
    irq = 7,
};

pub const Rights = packed struct(u64) {
    query: bool = false,
    config_read: bool = false,
    config_write: bool = false,
    bar_info: bool = false,
    bar_map: bool = false,
    dma_alloc: bool = false,
    dma_map_user: bool = false,
    irq_bind: bool = false,
    bus_master: bool = false,
    reset: bool = false,
    power: bool = false,
    hotplug_observe: bool = false,
    grant: bool = false,
    _reserved: u51 = 0,
};

pub const known_rights_mask: u64 = (1 << 13) - 1;
pub const rights_grant_bit: u64 = 1 << 12;

pub const DmaDirection = enum(u2) {
    to_device = 1,
    from_device = 2,
    bidirectional = 3,
};

pub const IrqKind = enum(u2) {
    auto = 0,
    intx = 1,
    msi = 2,
    msix = 3,
};

pub fn rightsFromBits(bits: u64) Rights {
    return @bitCast(bits & known_rights_mask);
}

pub fn rightsToBits(rights: Rights) u64 {
    return @as(u64, @bitCast(rights)) & known_rights_mask;
}

pub const snapshot_word_count: usize = 11;
pub const snapshot_fd_index: usize = 0;
pub const snapshot_kind_index: usize = 1;
pub const snapshot_rights_index: usize = 2;
pub const snapshot_owner_index: usize = 3;
pub const snapshot_device_index: usize = 4;
pub const snapshot_object_id_index: usize = 5;
pub const snapshot_user_va_index: usize = 6;
pub const snapshot_iova_index: usize = 7;
// DEVICE: iova/size describe one continuous translated DMA aperture (zero
// size if unavailable), not a DMA mask. DMA_BUFFER/MAPPING retain their usual
// allocation address/size meaning. No syscall or word-layout change.
pub const snapshot_size_index: usize = 8;
pub const snapshot_index_index: usize = 9;
pub const snapshot_flags_index: usize = 10;
/// Terminal DMA translation failure; distinct from per-object low 32-bit flags.
pub const snapshot_flag_dma_quarantined: u64 = @as(u64, 1) << 32;
/// This device has a live isolated translation domain; absent in legacy mode.
pub const snapshot_flag_dma_translated: u64 = @as(u64, 1) << 33;
pub const snapshot_flag_irq_retired: u64 = @as(u64, 1) << 34;
pub const snapshot_flag_platform_source: u64 = @as(u64, 1) << 35;
pub const platform_function_word_count: usize = 8;
pub const platform_device_i8042: u64 = 1;
pub const platform_device_acpi_ec: u64 = 2;
pub const platform_device_gpio: u64 = 3;
pub const platform_flag_ecdt: u64 = 4;
pub const platform_flag_fadt_8042: u64 = 1;
pub const platform_flag_controller_write: u64 = 2;
pub const platform_irq_active_low: u64 = 1;
pub const platform_irq_level: u64 = 2;
pub const irq_route_word_count: usize = 3;

pub const bar_info_word_count: usize = 4;
/// Bootstrap-owner PCI_ENUMERATE: index=maxInt(u64) writes the count and
/// returns 0; otherwise writes resource/vendor/device/subsystem/class/B/D/F.
/// PCI_CLAIM(index) creates the sole transferable Device FD for that entry.
pub const pci_function_word_count: usize = 8;
pub const bar_info_start_index: usize = 0;
pub const bar_info_end_index: usize = 1;
pub const bar_info_size_index: usize = 2;
pub const bar_info_flags_index: usize = 3;

pub const bar_flag_io: u64 = 1 << 0;
pub const bar_flag_mem: u64 = 1 << 1;
pub const bar_flag_prefetchable: u64 = 1 << 2;
pub const bar_flag_64bit: u64 = 1 << 3;
pub const known_bar_flags_mask: u64 =
    bar_flag_io |
    bar_flag_mem |
    bar_flag_prefetchable |
    bar_flag_64bit;

pub const mmio_map_flag_replace_existing: u64 = 1 << 0;
pub const mmio_map_flag_read_only: u64 = 1 << 1;
// Export a revocable memory object instead of mapping into the caller.
// address names a u64 array of BAR-relative page offsets, size is the
// resulting logical byte length, and the scalar BAR offset must be zero.
pub const mmio_map_flag_export_vmo: u64 = 1 << 5;
pub const MmioCache = enum(u3) { uc = 0, uc_minus = 1, wc = 2, wb = 3, wt = 4, wp = 5 };
pub const mmio_map_cache_shift: u6 = 2;
pub const mmio_map_cache_mask: u64 = 7 << mmio_map_cache_shift;
pub const mmio_map_known_flags_mask: u64 = mmio_map_flag_replace_existing |
    mmio_map_flag_read_only | mmio_map_cache_mask | mmio_map_flag_export_vmo;
pub const dma_iova_kernel_choose: u64 = std.math.maxInt(u64);
pub const dma_buffer_known_flags_mask: u64 = 0;
pub const dma_mapping_known_flags_mask: u64 = 0;
pub const dma_mapping_pages_max_pages: usize = 512;
pub const dma_pool_known_flags_mask: u64 = 0;
pub const dma_pool_max_pages: usize = 16384;
pub const irq_known_flags_mask: u64 = 0;

pub const DmaMappingPagesLayout = struct {
    first_page_va: u64,
    first_page_offset: u64,
    end_va_exclusive: u64,
    page_count: usize,
    output_size_bytes: u64,
};

pub fn dmaMappingPagesLayout(user_va: u64, size: u64) ?DmaMappingPagesLayout {
    if (user_va == 0 or size == 0) return null;
    const end_va, const end_overflow = @addWithOverflow(user_va, size);
    if (end_overflow != 0) return null;
    const first_page_va = user_va & ~@as(u64, 4095);
    const first_page_offset = user_va - first_page_va;
    const span, const span_overflow = @addWithOverflow(first_page_offset, size);
    if (span_overflow != 0) return null;
    const rounded_span, const rounded_overflow = @addWithOverflow(span, 4095);
    if (rounded_overflow != 0) return null;
    const page_count_u64 = rounded_span / 4096;
    if (page_count_u64 == 0 or page_count_u64 > dma_mapping_pages_max_pages) return null;
    return .{
        .first_page_va = first_page_va,
        .first_page_offset = first_page_offset,
        .end_va_exclusive = end_va,
        .page_count = @intCast(page_count_u64),
        .output_size_bytes = page_count_u64 * @sizeOf(u64),
    };
}

pub fn rangesOverlap(first_start: u64, first_size: u64, second_start: u64, second_size: u64) ?bool {
    if (first_size == 0 or second_size == 0) return null;
    const first_end, const first_overflow = @addWithOverflow(first_start, first_size);
    const second_end, const second_overflow = @addWithOverflow(second_start, second_size);
    if (first_overflow != 0 or second_overflow != 0) return null;
    return first_start < second_end and second_start < first_end;
}

pub fn dmaMappingPagesOutputOverlapsInput(
    layout: DmaMappingPagesLayout,
    output_va: u64,
) ?bool {
    const input_page_span, const span_overflow = @mulWithOverflow(
        @as(u64, @intCast(layout.page_count)),
        @as(u64, 4096),
    );
    if (span_overflow != 0) return null;
    return rangesOverlap(
        layout.first_page_va,
        input_page_span,
        output_va,
        layout.output_size_bytes,
    );
}

pub const pci_bar_count: u32 = 6;
pub const pci_config_space_size: u32 = 4096;

pub const irq_poll_word_count: usize = 1;
pub const irq_poll_count_index: usize = 0;

comptime {
    std.debug.assert(syscall_capsule_query == syscall_capsule_first + 0);
    std.debug.assert(syscall_capsule_platform_enumerate == syscall_capsule_first + 1);
    std.debug.assert(syscall_capsule_platform_claim == syscall_capsule_first + 2);
    std.debug.assert(syscall_capsule_io_read == syscall_capsule_first + 3);
    std.debug.assert(syscall_capsule_io_write == syscall_capsule_first + 4);
    std.debug.assert(syscall_capsule_derive_mmio == syscall_capsule_first + 5);
    std.debug.assert(syscall_capsule_derive_dma_buffer == syscall_capsule_first + 6);
    std.debug.assert(syscall_capsule_derive_dma_mapping == syscall_capsule_first + 7);
    std.debug.assert(syscall_capsule_derive_dma_mapping_pages == syscall_capsule_first + 8);
    std.debug.assert(syscall_capsule_derive_dma_mapping_from_buffer == syscall_capsule_first + 9);
    std.debug.assert(syscall_capsule_dma_set_enabled == syscall_capsule_first + 10);
    std.debug.assert(syscall_capsule_derive_irq == syscall_capsule_first + 11);
    std.debug.assert(syscall_capsule_irq_route == syscall_capsule_first + 12);
    std.debug.assert(syscall_capsule_irq_set_mask == syscall_capsule_first + 13);
    std.debug.assert(syscall_capsule_irq_poll == syscall_capsule_first + 14);
    std.debug.assert(syscall_capsule_irq_quiesce == syscall_capsule_first + 15);
    std.debug.assert(syscall_capsule_irq_retire == syscall_capsule_first + 16);
    std.debug.assert(syscall_capsule_pci_enumerate == syscall_capsule_first + 17);
    std.debug.assert(syscall_capsule_pci_claim == syscall_capsule_first + 18);
    std.debug.assert(syscall_capsule_pci_config_read == syscall_capsule_first + 19);
    std.debug.assert(syscall_capsule_pci_config_write == syscall_capsule_first + 20);
    std.debug.assert(syscall_capsule_pci_bar_info == syscall_capsule_first + 21);
    std.debug.assert(syscall_capsule_dma_pool_create == syscall_capsule_first + 22);
}

test "capsule rights mask strips reserved bits" {
    const rights = rightsFromBits(std.math.maxInt(u64));
    try std.testing.expectEqual(known_rights_mask, rightsToBits(rights));
}

test "capsule syscall range is stable and contiguous" {
    try std.testing.expect(isCapsuleSyscall(syscall_capsule_query));
    try std.testing.expect(isCapsuleSyscall(syscall_capsule_dma_pool_create));
    try std.testing.expect(!isCapsuleSyscall(syscall_capsule_first - 1));
    try std.testing.expect(!isCapsuleSyscall(syscall_capsule_last + 1));
    try std.testing.expectEqual(@as(usize, 23), syscall_capsule_count);
}

test "DMA mapping page layout checks boundaries and overflow" {
    const aligned = dmaMappingPagesLayout(0x4000, 4096).?;
    try std.testing.expectEqual(@as(usize, 1), aligned.page_count);
    try std.testing.expectEqual(@as(u64, 0), aligned.first_page_offset);
    try std.testing.expectEqual(@as(u64, 8), aligned.output_size_bytes);

    const unaligned = dmaMappingPagesLayout(0x4fff, 4096).?;
    try std.testing.expectEqual(@as(usize, 2), unaligned.page_count);
    try std.testing.expectEqual(@as(u64, 4095), unaligned.first_page_offset);

    const max_size = @as(u64, dma_mapping_pages_max_pages) * 4096 - 4095;
    try std.testing.expectEqual(
        dma_mapping_pages_max_pages,
        dmaMappingPagesLayout(0x4fff, max_size).?.page_count,
    );
    try std.testing.expect(dmaMappingPagesLayout(0x4fff, max_size + 1) == null);
    try std.testing.expect(dmaMappingPagesLayout(0x4000, 0) == null);
    try std.testing.expect(dmaMappingPagesLayout(std.math.maxInt(u64) - 1, 2) == null);
}

test "DMA mapping page output must not overlap the DMA range" {
    const layout = dmaMappingPagesLayout(0x4000, 8192).?;
    try std.testing.expectEqual(false, dmaMappingPagesOutputOverlapsInput(layout, 0x8000).?);
    try std.testing.expectEqual(true, dmaMappingPagesOutputOverlapsInput(layout, 0x5ff8).?);
    try std.testing.expect(dmaMappingPagesOutputOverlapsInput(layout, std.math.maxInt(u64)) == null);

    const same_page = dmaMappingPagesLayout(0x4ff0, 8).?;
    const output_va: u64 = 0x4100;
    try std.testing.expectEqual(
        false,
        rangesOverlap(0x4ff0, 8, output_va, same_page.output_size_bytes).?,
    );
    try std.testing.expectEqual(
        true,
        dmaMappingPagesOutputOverlapsInput(same_page, output_va).?,
    );
}
