const std = @import("std");
const vm = @import("memory/user_vm.zig");
const kernel = @import("kernel.zig");
var invocation_allocator = kernel.InvocationStorageTestAllocator{};
const mtrr = @import("arch/x86_64/mtrr.zig");

test "MMIO overlay dense page-view mmap preserves offsets and rejects incomplete backing" {
    const sc = @import("syscall/numbers.zig");
    const abi = @import("kernel_abi_root").vm_abi;
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 8 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 8);
    const backing = try sharedResident(&f, 4);
    const view = try f.state.createNativePageView(backing, 4);
    try f.state.installNativeVmoPageViewPages(view, 0, &.{ 2, 0, 3, 0 }, f.free_list);
    f.state.nativeVmoSlot(view).?.page_view_max_prot = .{ .read = true };
    const object = try f.state.createKernelObject(.vmo, .{ .vmo = view });
    const fd = try f.state.installFd(owner, object, .{ .close = true, .map_read = true }, .{}, 16);
    try std.testing.expectEqual(base, try f.syscall(sc.syscall_mmap, .{ fd, base, 3 * 4096, abi.prot_read, abi.mmap_shared, 4096 }));
    for ([_]usize{ 0, 3, 0 }, 0..) |index, page| {
        try std.testing.expectEqual(f.state.nativeVmoPagePaddr(backing, index), vm.lookupUserMappedPaddrForVa(owner, base + page * 4096));
    }
    const inaccessible = base + 3 * 4096;
    try std.testing.expectEqual(inaccessible, try f.syscall(sc.syscall_mmap, .{ fd, inaccessible, 3 * 4096, 0, abi.mmap_shared, 4096 }));
    for (0..3) |page|
        try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, inaccessible + page * 4096));

    const incomplete = try f.state.createNativePageView(backing, 3);
    try f.state.installNativeVmoPageViewPages(incomplete, 0, &.{ 2, 1 }, f.free_list);
    f.state.nativeVmoSlot(incomplete).?.page_view_max_prot = .{ .read = true };
    const incomplete_object = try f.state.createKernelObject(.vmo, .{ .vmo = incomplete });
    const incomplete_fd = try f.state.installFd(owner, incomplete_object, .{ .close = true, .map_read = true }, .{}, 16);
    const vacant = inaccessible + 3 * 4096;
    try std.testing.expectEqual(sc.syscall_err_map, try f.syscall(sc.syscall_mmap, .{ incomplete_fd, vacant, 3 * 4096, abi.prot_read, abi.mmap_shared, 0 }));
    try std.testing.expect(f.state.vmaEntryForVaConst(owner, vacant) == null);
    for (0..3) |page|
        try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, vacant + page * 4096));

    vm.clearUserAddressSpace(owner);
    f.state.releasePrincipalNativeMemory(owner, f.free_list);
}

test "MMIO overlay pager admission survives unrelated RAM cache policy" {
    const copy = @import("user_copy.zig");
    const policy = @import("memory/ram_cache_policy.zig");
    var fixture = try MmioRetirementFixture.start();
    defer fixture.end();
    // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    defer copy.publishRamCacheSnapshot(null);
    const state = fixture.state;
    const client = kernel.processPrincipalFromIndex(1).?;
    const port = try state.createPagerPortFd(owner, .{}, 16);
    const fd = try state.createPagerVmoFd(owner, 8192, .{
        .close = true,
        .map_read = true,
        .map_write = true,
        .map_exec = true,
        .pager_attach = true,
    }, .{}, 16);
    _ = try state.attachPagerVmo(owner, port, fd, 1);
    const ref = state.nativeVmoRefForFd(owner, fd).?;
    // The resolver must still distinguish a missing pager source from an
    // anonymous zero page; only mapping admission may accept that absence.
    try std.testing.expectEqual(@as(?u64, null), state.nativeVmoResolvedPagePaddrOrZero(ref, 0));
    _ = try state.mmapFdIntoProcess(owner, fd, client, base, 8192, .{ .read = true, .exec = true }, .{ .private = true }, 0);
    const spans = [_]policy.Span{.{ .base = physical, .bytes = 4096, .owner = 9, .mode = .wc, .pat_slot = 4 }};
    const active: policy.Snapshot = .{ .policy = &spans };
    copy.publishRamCacheSnapshot(&active);
    _ = try state.mmapFdIntoProcess(owner, fd, client, base + 8192, 8192, .{ .read = true, .write = true }, .{ .private = true }, 0);
    _ = try state.mmapFdIntoProcess(owner, fd, client, base + 16384, 8192, .{ .read = true, .exec = true }, .{ .private = true }, 0);
    try state.setVmaProtRange(client, base, 8192, .{ .read = true });
    try state.setVmaProtRange(client, base, 8192, .{ .read = true, .exec = true });
    try std.testing.expectEqual(@as(?u64, null), state.nativeVmoResolvedPagePaddrOrZero(ref, 0));
    try std.testing.expect(state.nativeVmoUnsuppliedPagerPage(ref, 0));
    try std.testing.expect(!state.nativeVmoUnsuppliedPagerPage(ref, 2));
    try std.testing.expect(!state.nativeVmoUnsuppliedPagerPage(.{ .index = ref.index, .generation = ref.generation + 1 }, 0));

    const child = kernel.processPrincipalFromIndex(2).?;
    try state.cloneVmaTableForFork(client, child);
    state.markForkCowVmasCommitted(client);
    const fault = state.pendingPagerFaultPage(child, base + 4096, false, true) orelse return error.TestUnexpectedResult;
    try std.testing.expectEqual(ref, fault.vmo);
    try std.testing.expectEqual(@as(u32, 1), fault.index);

    const slot = state.nativeVmoSlot(ref).?;
    const store_owner = slot.page_store_owner;
    slot.page_store_owner ^= 1;
    try std.testing.expect(!state.nativeVmoUnsuppliedPagerPage(ref, 0));
    try std.testing.expectError(kernel.KernelError.InvalidState, state.mmapFdIntoProcess(owner, fd, client, base + 24576, 8192, .{ .read = true }, .{ .private = true }, 0));
    slot.page_store_owner = store_owner;
    try std.testing.expectError(kernel.KernelError.InvalidState, state.mmapFd(owner, fd, base + 24576, 8192, .{ .read = true }, .{ .private = true }, 0));

    // Once supplied, the same pager must undergo the normal physical cache
    // checks; accepting holes must not exempt its resident pages.
    copy.publishRamCacheSnapshot(null);
    try fixture.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 16 * 4096 }});
    try fixture.free_list.seedContiguousRange(physical, 16);
    const supplied = (try state.allocPhysicalPage(fixture.free_list)).paddr;
    try state.publishPagerPages(ref, 0, &.{supplied}, fixture.free_list);
    try std.testing.expect(!state.nativeVmoUnsuppliedPagerPage(ref, 0));
    try std.testing.expectEqual(@as(?u64, supplied), state.nativeVmoResolvedPagePaddrOrZero(ref, 0));
    const resident_spans = [_]policy.Span{.{ .base = supplied, .bytes = 4096, .owner = 9, .mode = .wc, .pat_slot = 4 }};
    const cached: policy.Snapshot = .{ .policy = &resident_spans };
    const pending: policy.Snapshot = .{ .pending = &resident_spans };
    for ([_]*const policy.Snapshot{ &cached, &pending }) |snapshot_policy| {
        copy.publishRamCacheSnapshot(snapshot_policy);
        for ([_]kernel.VmaProt{ .{ .read = true, .exec = true }, .{ .read = true, .write = true } }) |prot|
            try std.testing.expectError(kernel.KernelError.InvalidState, state.mmapFdIntoProcess(owner, fd, client, base + 24576, 8192, prot, .{ .private = true }, 0));
    }
    copy.publishRamCacheSnapshot(null);
    _ = try state.mmapFdIntoProcess(owner, fd, client, base + 24576, 8192, .{ .read = true, .exec = true }, .{ .private = true }, 0);
}

test "MMIO overlay RAM admission of sparse anonymous and pager VMOs checks only resident pages" {
    try checkSparseAdmission(.anonymous);
    try checkSparseAdmission(.pager);
}

fn checkSparseAdmission(kind: kernel.NativeVmoKind) !void {
    const copy = @import("user_copy.zig");
    const policy = @import("memory/ram_cache_policy.zig");
    const vma_state = @import("state/vma.zig");
    var fixture = try MmioRetirementFixture.start();
    defer fixture.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    defer copy.publishRamCacheSnapshot(null);
    const state = fixture.state;
    // 2 TiB logical, like the isolated LPR reservations: the per-page path
    // resolves ~5.4e8 pages per call.
    const size: u64 = 2 << 40;
    const ref = try state.createNativeVmoWithPageStore(kind, size, false);
    try state.retainNativeVmo(ref);
    defer state.releaseNativeVmoWithFreeList(ref, fixture.free_list);
    try fixture.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 64 * 4096 }});
    try fixture.free_list.seedContiguousRange(physical, 64);
    const slot = state.nativeVmoSlot(ref).?;
    if (kind == .pager) {
        var pages: [1]kernel.types.BackedPage = undefined;
        try std.testing.expectError(kernel.KernelError.InvalidState, state.nativeVmoAdmissionResidentPages(ref, 0, 1, &pages));
    }
    try kernel.KernelState.ensureNativeVmoPageStore(slot);
    // 40 resident pages: more than one 32-entry snapshot chunk, so the last
    // ones are seen only if the cursor advances past the first chunk.
    const stride: usize = 13_000_000;
    var resident: [40]u64 = undefined;
    for (&resident, 0..) |*pa, i| {
        pa.* = (try state.allocPhysicalPage(fixture.free_list)).paddr;
        try kernel.setVmoBackingPageStorePaddr(slot.page_store_start, slot.page_count, i * stride, slot.page_store_owner, pa.*, fixture.free_list);
    }
    const last_va: u64 = 39 * stride * 4096;
    const spans = [_]policy.Span{.{ .base = resident[39], .bytes = 4096, .owner = 9, .mode = .wc, .pat_slot = 4 }};
    const active: policy.Snapshot = .{ .policy = &spans };
    const pending: policy.Snapshot = .{ .pending = &spans };
    const E = kernel.KernelError.InvalidState;
    copy.publishRamCacheSnapshot(&active);
    // A cached page in the second chunk refuses private, fork-COW and exec
    // mappings over the whole range; a shared read mapping is admitted.
    try std.testing.expectError(E, vma_state.validateRamAdmission(state, ref, 0, size, .{ .read = true }, .{ .private = true }));
    try std.testing.expectError(E, vma_state.validateRamAdmission(state, ref, 0, size, .{ .read = true }, .{ .shared = true, .fork_cow = true }));
    try std.testing.expectError(E, vma_state.validateRamAdmission(state, ref, 0, size, .{ .read = true, .exec = true }, .{ .shared = true }));
    try vma_state.validateRamAdmission(state, ref, 0, size, .{ .read = true }, .{ .shared = true });
    // Ranges that exclude it, including one starting inside a hole.
    try vma_state.validateRamAdmission(state, ref, 0, last_va, .{ .read = true }, .{ .private = true });
    try vma_state.validateRamAdmission(state, ref, last_va + 4096, size - last_va - 4096, .{ .read = true }, .{ .private = true });
    try std.testing.expectError(E, vma_state.validateRamAdmission(state, ref, last_va - 4096, 8192, .{ .read = true }, .{ .private = true }));
    // Pending policy blocks the page for every mapping.
    copy.publishRamCacheSnapshot(&pending);
    try std.testing.expectError(E, vma_state.validateRamAdmission(state, ref, 0, size, .{ .read = true }, .{ .shared = true }));
    copy.publishRamCacheSnapshot(&active);
    // Out of range and owner mismatches fail as a null per-page resolution.
    try std.testing.expectError(E, vma_state.validateRamAdmission(state, ref, size - 4096, 8192, .{ .read = true }, .{ .shared = true }));
    const store_owner = slot.page_store_owner;
    slot.page_store_owner ^= 1;
    try std.testing.expectError(E, vma_state.validateRamAdmission(state, ref, 0, 4096, .{ .read = true }, .{ .shared = true }));
    slot.page_store_owner = store_owner;
    slot.page_store_start.owner ^= 1;
    try std.testing.expectError(E, vma_state.validateRamAdmission(state, ref, 0, 4096, .{ .read = true }, .{ .shared = true }));
    slot.page_store_start.owner = store_owner;
    try vma_state.validateRamAdmission(state, ref, 0, 4096, .{ .read = true }, .{ .shared = true });
}

test "MMIO overlay overflow storage tests" {
    _ = @import("memory/pt_storage.zig");
    _ = @import("page_fault_log.zig");
    _ = @import("state/vma.zig");
    _ = @import("memory/ram_cache_commit.zig");
    _ = @import("memory/ram_cache_request.zig");
    _ = @import("memory/ram_cache_storage.zig");
    _ = @import("syscall/ram_cache.zig");
    _ = @import("memory/pmm.zig");
}

test "MMIO overlay eager scatter mappings inherit mixed RAM policy atomically" {
    const copy = @import("user_copy.zig");
    const policy = @import("memory/ram_cache_policy.zig");
    init();
    defer cleanup();
    defer copy.publishRamCacheSnapshot(null);
    const spans = [_]policy.Span{.{ .base = physical + 4096, .bytes = 4096, .owner = 7, .mode = .wc, .pat_slot = 4 }};
    const pending: policy.Snapshot = .{ .pending = &spans };
    copy.publishRamCacheSnapshot(&pending);
    const pages = [_]u64{ physical, physical + 4096 };
    try std.testing.expect(!vm.mapTrustedUserPaddrsWithProt(owner, base, &pages, .{ .read = true }));
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, base));
    const active: policy.Snapshot = .{ .policy = &spans };
    copy.publishRamCacheSnapshot(&active);
    try std.testing.expect(!vm.mapTrustedUserPaddrsWithProt(owner, base, &pages, .{ .read = true, .exec = true }));
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, base));
    try std.testing.expect(!vm.mapUserMmioLinearRegionWithProt(owner, base, physical, 8192, .{ .read = true }, .uc));
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, base));
    try std.testing.expect(vm.mapTrustedUserPaddrsWithProt(owner, base, &pages, .{ .read = true, .write = true }));
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    try std.testing.expectEqual(@as(u64, 0), spaces[0].ptPage(slot)[0] & 0x98);
    try std.testing.expectEqual(@as(u64, 0x80), spaces[0].ptPage(slot)[1] & 0x98);
    const saved = spaces[0].ptPage(slot).*;
    for ([_]bool{ false, true }) |sparse| {
        const ok = if (sparse)
            vm.protectPresentUserLinearRegionWithProt(owner, base, 8192, .{ .read = true, .exec = true })
        else
            vm.protectUserLinearRegionWithProt(owner, base, 8192, .{ .read = true, .exec = true });
        try std.testing.expect(!ok);
        try std.testing.expectEqualSlices(u64, &saved, spaces[0].ptPage(slot));
    }
    copy.publishRamCacheSnapshot(&pending);
    try std.testing.expect(!vm.remapTrustedUserPaddrsWithProt(owner, base, &pages, .{ .read = true }));
    try std.testing.expect(!vm.mapOrRemapTrustedUserPaddrsWithProt(owner, base, &pages, .{ .read = true }));
    try std.testing.expectEqualSlices(u64, &saved, spaces[0].ptPage(slot));
    copy.publishRamCacheSnapshot(&active);
    try std.testing.expect(vm.remapTrustedUserPaddrsWithProt(owner, base, &pages, .{ .read = true }));
    try std.testing.expectEqual(@as(u64, 0x80), spaces[0].ptPage(slot)[1] & 0x98);
    try std.testing.expect(vm.mapOrRemapTrustedUserPaddrsWithProt(owner, base, &pages, .{ .read = true, .write = true }));
    spaces[0].ptPage(slot)[1] |= (1 << 5) | (1 << 6);
    try std.testing.expect(vm.protectUserLinearRegionWithProt(owner, base, 8192, .{ .read = true }));
    try std.testing.expectEqual(@as(u64, 0xe0), spaces[0].ptPage(slot)[1] & 0xf8);
    try std.testing.expect(vm.invalidatePresentUserPaddrsIfCurrent(owner, base, &pages));
    copy.publishRamCacheSnapshot(&pending);
    try std.testing.expect(!vm.installInvalidatedUserPaddrsWithProt(owner, base, &pages, .{ .read = true }));
    try std.testing.expectEqual(@as(u64, 0), spaces[0].ptPage(slot)[0]);
    copy.publishRamCacheSnapshot(&active);
    try std.testing.expect(vm.installInvalidatedUserPaddrsWithProt(owner, base, &pages, .{ .read = true }));
    try std.testing.expectEqual(@as(u64, 0x80), spaces[0].ptPage(slot)[1] & 0x98);
}

test "MMIO overlay RAM fault mapping honors physical policy and pending exclusion" {
    const copy = @import("user_copy.zig");
    const policy = @import("memory/ram_cache_policy.zig");
    init();
    defer cleanup();
    defer copy.publishRamCacheSnapshot(null);
    const span = [_]policy.Span{.{
        .base = physical,
        .bytes = 8192,
        .owner = 7,
        .mode = .wc,
        .pat_slot = 4,
    }};
    const snapshot_policy: policy.Snapshot = .{ .policy = &span };
    copy.publishRamCacheSnapshot(&snapshot_policy);
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, .{
        .paddr = physical,
        .prot = .{ .read = true, .write = true },
    }));
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    try std.testing.expectEqual(@as(u64, 0x80), spaces[0].ptPage(slot)[0] & 0x98);
    try std.testing.expect(!vm.mapNativeVmaFaultPage(owner, base + 4096, .{
        .paddr = physical + 4096,
        .prot = .{ .read = true, .exec = true },
    }));
    const pending: policy.Snapshot = .{ .policy = &span, .pending = &span };
    copy.publishRamCacheSnapshot(&pending);
    try std.testing.expect(!vm.mapNativeVmaFaultPage(owner, base + 4096, .{
        .paddr = physical + 4096,
        .prot = .{ .read = true },
    }));
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, base + 4096));
}

test "MMIO overlay RAM cache captures cross-process aliases and preserves late hardware bits" {
    init();
    defer cleanup();
    const nx: u64 = @as(u64, 1) << 63;
    var leaves: [2]*u64 = undefined;
    for (spaces[0..2], 0..) |*space, i| {
        space.cr3 = 0x1000 + i * 4096;
        const slot = vm.ensureUserPtSlotForPd(space, 1, 0, 0).?;
        leaves[i] = &space.ptPage(slot)[i];
        leaves[i].* = physical | nx | 5 | (if (i == 0) @as(u64, 2) else 0) | (1 << 10);
        // An unrelated physical page must not get swept into the transition.
        writeFixturePte(space, slot, 7, (physical + 4096) | nx | 7);
    }
    var scratch: [2]vm.RamCacheUserAlias = undefined;
    const allocations = pt_alloc_calls;
    const live = pt_live_pages;
    try std.testing.expectEqual(@as(usize, 2), try vm.prepareRamCacheUserAliases(&.{physical}, &scratch));
    try std.testing.expectEqual(owner, scratch[0].principal);
    try std.testing.expectEqual(kernel.processPrincipalFromIndex(1).?, scratch[1].principal);
    try std.testing.expectEqual(base + 4096, scratch[1].va);
    // Model A set after preflight, then D written back during the shootdown.
    leaves[0].* |= 1 << 5;
    vm.withdrawRamCacheUserAliases(&scratch);
    for (leaves) |leaf| try std.testing.expectEqual(@as(u64, 0), leaf.* & 1);
    leaves[0].* |= 1 << 6;
    const before_flush = flushes;
    vm.flushRamCacheUserAliases(&scratch);
    try std.testing.expectEqual(before_flush + 2, flushes);
    // Synthetic tables only: production publication additionally needs the
    // supervisor withdrawal and all-CPU cache drain, not just this TLB hook.
    vm.publishRamCacheUserAliases(&scratch, 4);
    vm.flushRamCacheUserAliases(&scratch);
    for (leaves, 0..) |leaf, i| {
        try std.testing.expectEqual(@as(u64, 0x80), leaf.* & 0x98);
        try std.testing.expectEqual(@as(u64, if (i == 0) 2 else 0), leaf.* & 2);
        try std.testing.expectEqual(nx | (1 << 10) | 5, leaf.* & (nx | (1 << 10) | 5));
    }
    try std.testing.expectEqual(@as(u64, 0x60), leaves[0].* & 0x60);
    try std.testing.expectEqual(@as(usize, 2), try vm.prepareRamCacheUserAliases(&.{physical}, &scratch));
    vm.withdrawRamCacheUserAliases(&scratch);
    vm.flushRamCacheUserAliases(&scratch);
    vm.publishRamCacheUserAliases(&scratch, 0);
    vm.flushRamCacheUserAliases(&scratch);
    for (leaves) |leaf| try std.testing.expectEqual(@as(u64, 0), leaf.* & 0x98);
    try std.testing.expectEqual(allocations, pt_alloc_calls);
    try std.testing.expectEqual(live, pt_live_pages);
}

test "MMIO overlay RAM alias preflight failure never changes PTEs" {
    init();
    defer cleanup();
    spaces[0].cr3 = 0x1000;
    const nx: u64 = @as(u64, 1) << 63;
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    const pt = spaces[0].ptPage(slot);
    const entry = physical | nx | 7;
    pt[0] = entry;
    pt[1] = entry;
    var scratch: [2]vm.RamCacheUserAlias = undefined;
    try std.testing.expectError(error.NoSpace, vm.prepareRamCacheUserAliases(&.{physical}, scratch[0..1]));
    try std.testing.expectEqual(entry, pt[0]);
    try std.testing.expectEqual(entry, pt[1]);
    pt[1] &= ~nx;
    try std.testing.expectError(error.ExecutableAlias, vm.prepareRamCacheUserAliases(&.{physical}, &scratch));
    try std.testing.expectEqual(entry, pt[0]);
    pt[1] = entry | (1 << 8);
    try std.testing.expectError(error.GlobalAlias, vm.prepareRamCacheUserAliases(&.{physical}, &scratch));
    pt[1] = entry;
    for ([_][]const u64{ &.{}, &.{0}, &.{physical + 1}, &.{ physical, physical }, &.{ physical + 4096, physical } }) |invalid|
        try std.testing.expectError(error.Invalid, vm.prepareRamCacheUserAliases(invalid, &scratch));
    // A target hidden inside a huge mapping cannot evade the 4 KiB scan.
    _ = spaces[0].pd_store.ensurePage(1, ptAllocator()).?;
    spaces[0].pdPml4Index(1).* = 2;
    spaces[0].pdPage(1).*[0] = physical | nx | 0x87;
    try std.testing.expectError(error.LargeAlias, vm.prepareRamCacheUserAliases(&.{physical + 4096}, &scratch));
    spaces[0].pdPage(1).*[0] = 0;
    _ = spaces[0].pdp_store.ensurePage(1, ptAllocator()).?;
    spaces[0].pdpPml4Index(1).* = 2;
    spaces[0].pdpPage(1).*[0] = physical | nx | 0x87;
    try std.testing.expectError(error.LargeAlias, vm.prepareRamCacheUserAliases(&.{physical + 4096}, &scratch));
    try std.testing.expectEqual(entry, pt[0]);
    try std.testing.expectEqual(entry, pt[1]);
}

const owner = kernel.processPrincipalFromIndex(0).?;
const RamAliasSources = struct {
    const Source = @import("memory/ram_cache_paging.zig").AliasSource;
    items: [16]Source = undefined,
    count: usize = 0,
    fn visit(self: *RamAliasSources, source: Source) !void {
        if (self.count == self.items.len) return error.NoSpace;
        self.items[self.count] = source;
        self.count += 1;
    }
};

test "MMIO overlay RAM aliases contain only user leaves and reject copied supervisor leaves" {
    init();
    defer cleanup();
    const nx: u64 = @as(u64, 1) << 63;
    spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 0, 2, 0).?;
    const leaf = &spaces[0].ptPage(slot)[0];
    writeFixturePte(&spaces[0], slot, 0, physical | nx | 7);
    var sources: RamAliasSources = .{};
    try vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit);
    try std.testing.expectEqual(@as(usize, 1), sources.count);
    try std.testing.expect(sources.items[0] == .leaf);
    writeFixturePte(&spaces[0], slot, 0, leaf.* & ~@as(u64, 4));
    sources.count = 0;
    try std.testing.expectError(error.UnknownTopology, vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit));
    try std.testing.expectEqual(@as(usize, 0), sources.count);
}

test "MMIO overlay RAM alias bounds follow same-slot PFN replacements" {
    init();
    defer cleanup();
    const nx: u64 = @as(u64, 1) << 63;
    const other = physical + 4096;
    spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 0, 2, 0).?;
    var sources = RamAliasSources{};
    try vm.visitRamCacheProcessAliases(&.{other}, &sources, RamAliasSources.visit);
    vm.PlacementTestSupport.writePte(&spaces[0], slot, 0, physical | nx | 7);
    try vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit);
    try std.testing.expectEqual(@as(usize, 1), sources.count);
    vm.PlacementTestSupport.writePte(&spaces[0], slot, 0, other | 7);
    try std.testing.expectError(error.ExecutableAlias, vm.visitRamCacheProcessAliases(&.{other}, &sources, RamAliasSources.visit));
    vm.PlacementTestSupport.writePte(&spaces[0], slot, 0, other | nx | 7);
    sources.count = 0;
    try vm.visitRamCacheProcessAliases(&.{other}, &sources, RamAliasSources.visit);
    try std.testing.expectEqual(@as(usize, 1), sources.count);
}

test "MMIO overlay RAM refuses untracked large user branches without modifying them" {
    init();
    defer cleanup();
    spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
    _ = vm.ensureUserPtSlotForPd(&spaces[0], 0, 2, 0).?;
    const directory = &spaces[0].pdPage(0)[0];
    directory.* = physical | 0x83;
    const before = directory.*;
    var sources: RamAliasSources = .{};
    try std.testing.expectError(error.UnknownTopology, vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit));
    try std.testing.expectEqual(before, directory.*);
    try std.testing.expectEqual(@as(usize, 0), sources.count);
}

test "MMIO overlay RAM alias scan rejects unknown supervisor and global mappings" {
    init();
    defer cleanup();
    spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    var sources: RamAliasSources = .{};
    writeFixturePte(&spaces[0], slot, 0, physical | 3);
    try std.testing.expectError(error.UnknownTopology, vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit));
    writeFixturePte(&spaces[0], slot, 0, physical | 0x107 | (@as(u64, 1) << 63));
    try std.testing.expectError(error.GlobalAlias, vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit));
    writeFixturePte(&spaces[0], slot, 0, physical | 7);
    try std.testing.expectError(error.ExecutableAlias, vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit));
    try std.testing.expectEqual(@as(usize, 0), sources.count);
}

test "MMIO overlay RAM topology rejects detached PT before publishing aliases" {
    init();
    defer cleanup();
    spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    const leaf = &spaces[0].ptPage(slot)[0];
    const original = physical | 7 | (@as(u64, 1) << 63);
    writeFixturePte(&spaces[0], slot, 0, original);
    const parent = &spaces[0].pdPage(0).*[0];
    const linked = parent.*;
    var sources: RamAliasSources = .{};
    for ([_]u64{ 0, linked ^ 4096, linked | 0x10, linked | 0x80 }) |bad| {
        parent.* = bad;
        try std.testing.expectError(error.UnknownTopology, vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit));
        try std.testing.expectEqual(@as(usize, 0), sources.count);
        try std.testing.expectEqual(original, leaf.*);
    }
    parent.* = linked | (1 << 5);
    try vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit);
    try std.testing.expectEqual(@as(usize, 1), sources.count);
}

test "MMIO overlay RAM topology rejects supervisor parents in every permission combination" {
    init();
    defer cleanup();
    spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 0, 2, 0).?;
    const nx: u64 = @as(u64, 1) << 63;
    const parent = &spaces[0].pdPage(0).*[0];
    const table_pa = parent.* & 0x000f_ffff_ffff_f000;
    for ([_]u64{ 1, 3, 1 | nx, 3 | nx }) |flags| {
        parent.* = table_pa | flags;
        writeFixturePte(&spaces[0], slot, 0, physical | flags);
        for (0..2) |_| {
            var sources: RamAliasSources = .{};
            try std.testing.expectError(error.UnknownTopology, vm.visitRamCacheProcessAliases(&.{physical}, &sources, RamAliasSources.visit));
            try std.testing.expectEqual(@as(usize, 0), sources.count);
            try std.testing.expectEqual(table_pa | flags, parent.*);
        }
    }
}

const base: u64 = 1 << 39;
const physical: u64 = 0x8000_0000;
const pt_storage = @import("memory/pt_storage.zig");
var pt_context: u8 = 0;
var pt_alloc_calls: usize = 0;
var pt_fail_at: usize = 0;
var pt_live_pages: usize = 0;
var pt_release_fail: bool = false;

var teardown_check: ?struct { index: usize, pages: usize } = null;
fn allocatePt(_: *anyopaque, pages: usize) ?pt_storage.MappedExtent {
    std.debug.assert(pages == 1);
    pt_alloc_calls += 1;
    if (pt_alloc_calls == pt_fail_at) {
        if (g3_capture_on_failure) g3_retirement.?.* = G3Retirement.capture();
        return null;
    }
    const bytes = std.testing.allocator.alignedAlloc(u8, .fromByteUnits(4096), 4096) catch return null;
    pt_live_pages += 1;
    return .{ .allocation = .{ .physical = .fromInt(@intFromPtr(bytes.ptr)), .pages = 1, .region_id = 91 }, .bytes = bytes };
}
fn releasePt(_: *anyopaque, grant: pt_storage.PhysicalExtent) bool {
    if (g3_retirement) |probe| probe.returning(grant.physical.toInt());
    std.debug.assert(grant.pages == 1 and grant.region_id == 91);
    const page: pt_storage.PagePointer = @ptrFromInt(grant.physical.toInt());
    if (pt_release_fail) return false;
    retirement.returning(grant.physical.toInt(), grant.pages, .pt);
    const bytes: []align(4096) u8 = page;
    std.testing.allocator.free(bytes);
    pt_live_pages -= 1;
    return true;
}

test "MMIO overlay RAM kernel split rollback retains failed PMM returns for reuse" {
    init();
    defer cleanup();
    var directory: u64 = physical | 0x83;
    const source: RamAliasSources.Source = .{ .identity = .{ .directory = &directory, .base = physical, .alias_va = @import("arch/x86_64/direct_map.zig").base + (physical) } };
    var reservation = try vm.reserveRamCacheKernelSplit(source);
    const page = reservation.split.table;
    try std.testing.expectEqual(physical | 0x83, directory);
    pt_release_fail = true;
    reservation.releaseReservation();
    reservation.releaseReservation();
    try std.testing.expectEqual(@as(usize, 3), pt_live_pages); // PT, bank and directory.
    const allocated = pt_alloc_calls;
    pt_release_fail = false;
    reservation = try vm.reserveRamCacheKernelSplit(source);
    try std.testing.expectEqual(page, reservation.split.table);
    try std.testing.expectEqual(allocated, pt_alloc_calls);
    reservation.releaseReservation();
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages); // Empty bank and directory returned.
    try std.testing.expectEqual(physical | 0x83, directory);
}

test "MMIO overlay RAM PTE plan deduplicates aliases and commits reserved splits without allocation" {
    const plan_module = @import("memory/ram_cache_vm_plan.zig");
    const paging = @import("memory/ram_cache_paging.zig");
    init();
    defer cleanup();
    spaces[0].cr3 = 0x1000;
    _ = spaces[0].pd_store.ensurePage(0, ptAllocator()).?;
    spaces[0].pdPml4Index(0).* = 0;
    spaces[0].pdPdpIndex(0).* = 2;
    spaces[0].pd_page_used_len = 1;
    const original = physical | 0x83;
    spaces[0].pdPage(0).*[0] = original;
    var kernel_directory = original;
    var user_leaf = physical | 7 | (@as(u64, 1) << 63);
    const kernel_source: paging.AliasSource = .{ .identity = .{ .directory = &kernel_directory, .base = physical, .alias_va = @import("arch/x86_64/direct_map.zig").base + (physical) } };
    var leaves: [3]paging.Leaf = undefined;
    var splits: [2]plan_module.Split = undefined;
    var sources = [_]paging.AliasSource{ .{ .leaf = &user_leaf }, kernel_source, kernel_source, .{ .leaf = &user_leaf } };
    var plan = try plan_module.prepare(&.{physical}, &sources, &leaves, &splits);
    try std.testing.expectEqual(@as(usize, 2), plan.leaves.len);
    try std.testing.expectEqual(@as(usize, 1), plan.splits.len);
    try std.testing.expectEqual(original, kernel_directory);
    try std.testing.expectEqual(original, spaces[0].pdPage(0).*[0]);
    const allocated = pt_alloc_calls;
    try plan.validatePolicy(&.{});
    plan.withdraw();
    for (plan.leaves) |leaf| try std.testing.expectEqual(@as(u64, 0), leaf.entry.* & 1);
    // Host mock PTEs only. The real writer must complete the external
    // all-CPU TLB/cache barriers before this publication.
    plan.publish(4);
    for (plan.leaves) |leaf| {
        try std.testing.expectEqual(@as(u64, 0x80), leaf.entry.* & 0x98);
        try std.testing.expectEqual(@as(u64, 1), leaf.entry.* & 1);
    }
    try std.testing.expectEqual(allocated, pt_alloc_calls);
    const kernel_page = blk: {
        for (plan.splits) |split| switch (split) {
            .kernel => |owned| break :blk owned.split.table,
        };
        unreachable;
    };
    try std.testing.expect(vm.ramCacheKernelAliasSplitOwns(@import("arch/x86_64/direct_map.zig").base + physical, .large, @intFromPtr(kernel_page)));
    try std.testing.expect(!vm.ramCacheKernelAliasSplitOwns(@import("arch/x86_64/direct_map.zig").base + physical + (1 << 21), .large, @intFromPtr(kernel_page)));
    const pages_before_release = pt_live_pages;
    plan.release();
    plan.release();
    try std.testing.expectEqual(pages_before_release, pt_live_pages);
    // Synthetic kernel directory has no hardware readers. The kernel-owned
    // page would persist in production; detach explicitly to end this fixture.
    kernel_directory = original;
    vm.releaseRamCacheKernelSplitsForTest();
    try std.testing.expect(!vm.ramCacheKernelAliasSplitOwns(@import("arch/x86_64/direct_map.zig").base + physical, .large, @intFromPtr(kernel_page)));
}

test "MMIO overlay RAM direct huge and user aliases split together and retain ownership" {
    const plan_api = @import("memory/ram_cache_vm_plan.zig");
    const paging = @import("memory/ram_cache_paging.zig");
    const direct = @import("arch/x86_64/direct_map.zig");
    init();
    defer cleanup();
    const pa: u64 = 20 << 30;
    const pages = [_]u64{ pa + 4096, pa + (1 << 21) + 8192 };
    var pdp: [512]u64 align(4096) = @splat(0);
    const huge = &pdp[(pa >> 30) & 511];
    huge.* = pa | (@as(u64, 1) << 63) | 0x83;
    var records = [_]direct.Table{.{ .physical = @intFromPtr(&pdp), .words = &pdp }};
    var draft = direct.Draft{ .tables = &records, .published = true };
    draft.roots[0] = @intFromPtr(&pdp) | (@as(u64, 1) << 63) | 3;
    const layout = try direct.Layout.init(&.{.{ .base = pa, .bytes = 1 << 30, .usable = true }}, &.{}, 48, true);
    const SplitView = struct {
        pub fn borrow(_: @This(), va: u64, size: paging.LeafSize, address: u64) ?*[512]u64 {
            if (!vm.ramCacheKernelAliasSplitOwns(va, size, address)) return null;
            return @ptrFromInt(address);
        }
    };
    const Collector = struct {
        entries: []paging.AliasSource,
        used: usize = 0,
        pub fn visit(self: *@This(), source: paging.AliasSource) !void {
            if (self.used == self.entries.len) return error.NoSpace;
            self.entries[self.used] = source;
            self.used += 1;
        }
    };
    var direct_sources: [2]paging.AliasSource = undefined;
    var collector = Collector{ .entries = &direct_sources };
    try draft.visitAliases(layout, &pages, SplitView{}, &collector, Collector.visit);
    try std.testing.expectEqual(@as(usize, 1), collector.used);
    var user: u64 = pages[0] | (@as(u64, 1) << 63) | 7;
    var sources = [_]paging.AliasSource{
        direct_sources[0],
        .{ .leaf = &user },
    };
    var leaves: [4]paging.Leaf = undefined;
    var splits: [4]plan_api.Split = undefined;
    var plan = try plan_api.prepare(&pages, &sources, &leaves, &splits);
    defer plan.release();
    try std.testing.expectEqual(@as(usize, 3), plan.splits.len);
    try std.testing.expectEqual(@as(usize, 3), plan.leaves.len);
    try plan.validatePolicy(&.{});
    try plan.validateStorage(&pages);
    const allocation_calls = pt_alloc_calls;
    plan.withdraw();
    for (plan.leaves) |leaf| try std.testing.expectEqual(@as(u64, 0), leaf.entry.* & 1);
    // Native commit supplies the all-CPU ACK/cache barrier here.
    plan.publish(4);
    for (plan.leaves) |leaf| try std.testing.expectEqual(@as(u64, 0x81), leaf.entry.* & 0x99);
    try std.testing.expectEqual(allocation_calls, pt_alloc_calls);
    collector.used = 0;
    try draft.visitAliases(layout, &pages, SplitView{}, &collector, Collector.visit);
    try std.testing.expectEqual(@as(usize, 2), collector.used);
    for (direct_sources) |source| {
        try std.testing.expect(source == .leaf);
        try std.testing.expectEqual(@as(u64, 0x81), source.leaf.* & 0x99);
    }
    const saved_link = huge.*;
    huge.* = 0xdead000 | (@as(u64, 1) << 63) | 3;
    collector.used = 0;
    try std.testing.expectError(error.InvalidTable, draft.visitAliases(layout, &pages, SplitView{}, &collector, Collector.visit));
    huge.* = saved_link;
    const pd: *[512]u64 = @ptrFromInt(huge.* & 0x000f_ffff_ffff_f000);
    try std.testing.expect(vm.ramCacheKernelAliasSplitOwns(direct.base + pa, .huge, @intFromPtr(pd)));
    const pt: *[512]u64 = @ptrFromInt(pd[0] & 0x000f_ffff_ffff_f000);
    try std.testing.expect(vm.ramCacheKernelAliasSplitOwns(direct.base + pa, .large, @intFromPtr(pt)));
    try std.testing.expect(!vm.ramCacheKernelAliasSplitOwns(pa, .large, @intFromPtr(pt)));
    try std.testing.expectEqual(@as(u64, 0), pt[0] & 0x98); // Neighbor remains WB.
    try std.testing.expectEqual((pa + (2 << 21)) | (@as(u64, 1) << 63) | 0xe3, pd[2]);
}

test "MMIO overlay RAM huge split preparation failure keeps every live alias unchanged" {
    const plan_api = @import("memory/ram_cache_vm_plan.zig");
    const paging = @import("memory/ram_cache_paging.zig");
    const direct = @import("arch/x86_64/direct_map.zig");
    for (0..3) |capacity| {
        init();
        defer cleanup();
        const pa: u64 = 20 << 30;
        const original = pa | (@as(u64, 1) << 63) | 0x83;
        var huge = original;
        var sources = [_]paging.AliasSource{.{ .identity = .{
            .directory = &huge,
            .base = pa,
            .size = .huge,
            .alias_va = direct.base + pa,
        } }};
        var leaves: [2]paging.Leaf = undefined;
        var splits: [3]plan_api.Split = undefined;
        try std.testing.expectError(error.NoSpace, plan_api.prepare(&.{ pa + 4096, pa + (1 << 21) }, &sources, &leaves, splits[0..capacity]));
        try std.testing.expectEqual(original, huge);
        try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
    }
}

test "MMIO overlay RAM huge split allocation failures never expose partial PD PT chains" {
    const plan_api = @import("memory/ram_cache_vm_plan.zig");
    const paging = @import("memory/ram_cache_paging.zig");
    const direct = @import("arch/x86_64/direct_map.zig");
    var failures: usize = 0;
    var failure: usize = 1;
    while (true) : (failure += 1) {
        init();
        defer cleanup();
        const pa: u64 = 20 << 30;
        const original = pa | (@as(u64, 1) << 63) | 0x83;
        var huge = original;
        var sources = [_]paging.AliasSource{.{ .identity = .{
            .directory = &huge,
            .base = pa,
            .size = .huge,
            .alias_va = direct.base + pa,
        } }};
        var leaves: [2]paging.Leaf = undefined;
        var splits: [3]plan_api.Split = undefined;
        pt_fail_at = pt_alloc_calls + failure;
        if (plan_api.prepare(&.{ pa + 4096, pa + (1 << 21) }, &sources, &leaves, &splits)) |prepared| {
            var plan = prepared;
            plan.release();
            try std.testing.expectEqual(original, huge);
            try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
            break;
        } else |err| {
            try std.testing.expectEqual(error.OutOfMemory, err);
            failures += 1;
            try std.testing.expectEqual(original, huge);
            try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
        }
    }
    try std.testing.expect(failures >= 3); // PD plus two distinct PTs, including storage metadata.
}

test "MMIO overlay RAM PTE plan abort unwinds all unpublished split pages" {
    const plan_module = @import("memory/ram_cache_vm_plan.zig");
    const paging = @import("memory/ram_cache_paging.zig");
    init();
    defer cleanup();
    // The directory is lower in memory than the invalid leaf, so source
    // sorting still allocates a split before the second source fails.
    var entries: extern struct { directory: u64, unrelated: u64 } = .{
        .directory = physical | 0x83,
        .unrelated = physical + 4096 | 7,
    };
    const source: paging.AliasSource = .{ .identity = .{ .directory = &entries.directory, .base = physical, .alias_va = @import("arch/x86_64/direct_map.zig").base + (physical) } };
    var leaves: [2]paging.Leaf = undefined;
    var splits: [1]plan_module.Split = undefined;
    var sources = [_]paging.AliasSource{source};
    try std.testing.expectError(error.NoSpace, plan_module.prepare(&.{physical}, &sources, leaves[0..0], &splits));
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages); // Unpublished storage fully reclaimed.
    try std.testing.expectEqual(physical | 0x83, entries.directory);
    var invalid_sources = [_]paging.AliasSource{ source, .{ .leaf = &entries.unrelated } };
    try std.testing.expectError(error.Invalid, plan_module.prepare(&.{physical}, &invalid_sources, &leaves, &splits));
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
    try std.testing.expectEqual(physical | 0x83, entries.directory);
    var plan = try plan_module.prepare(&.{physical}, &sources, &leaves, &splits);
    try std.testing.expect(!vm.ramCacheKernelAliasSplitOwns(@import("arch/x86_64/direct_map.zig").base + physical, .large, splits[0].kernel.split.table_paddr));
    plan.release();
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
    try std.testing.expectEqual(physical | 0x83, entries.directory);
}

test "MMIO overlay RAM PTE plan refuses conflicting or pending physical policy" {
    const plan_module = @import("memory/ram_cache_vm_plan.zig");
    const paging = @import("memory/ram_cache_paging.zig");
    const policy = @import("memory/ram_cache_policy.zig");
    init();
    defer cleanup();
    var entry = physical | 0x87 | (@as(u64, 1) << 63);
    var leaves: [1]paging.Leaf = undefined;
    var splits: [0]plan_module.Split = .{};
    var sources = [_]paging.AliasSource{.{ .leaf = &entry }};
    var plan = try plan_module.prepare(&.{physical}, &sources, &leaves, &splits);
    defer plan.release();
    try std.testing.expectError(error.CacheAliasConflict, plan.validatePolicy(&.{}));
    const wc = [_]policy.Span{.{ .base = physical, .bytes = 4096, .owner = 7, .mode = .wc, .pat_slot = 4 }};
    try plan.validatePolicy(&.{ .policy = &wc });
    try std.testing.expectError(error.PendingTransition, plan.validatePolicy(&.{ .policy = &wc, .pending = &wc }));
    try std.testing.expectEqual(physical | 0x87 | (@as(u64, 1) << 63), entry);
}
fn ptAllocator() pt_storage.Allocator {
    return .{ .context = &pt_context, .acquire = allocatePt, .release = releasePt };
}
// Synthetic host tables are never installed in a CPU; no hardware references
// survive a test. Production callers require completed detach/shootdown.
fn cleanup() void {
    retirement = .{};
    @import("memory/free_page_list.zig").ReturnProbe.before_publish = null;
    for (&spaces) |*space| {
        space.pt_store.freeDetached();
        space.pd_store.freeDetached();
        space.pdp_store.freeDetached();
        space.scratch_store.freeDetached();
        vm.resetUserReservations(space);
        space.reservation_draft.deinit();
    }
    vm.releaseRamCacheKernelSplitsForTest();
    std.debug.assert(pt_live_pages == 0);
}
var spaces: [5]vm.UserAddressSpace align(4096) = @splat(.{});
var table: vm.UserAddressSpaceTable = undefined;
// One serial, fixture-local history for both PT storage and actual PMM returns.
// Every captured alias is a separate obligation; another CR3's flush cannot
// discharge it. Capture again on a new allocation/publication lifetime.
const RetirementOrder = struct {
    const Kind = enum { data, pt };
    const Record = struct {
        kind: Kind,
        space: usize,
        cr3: u64,
        slot: usize,
        va: u64,
        paddr: u64,
        root: *const u64,
        pdp: *const u64,
        parent: *const u64,
        leaf: ?*const u64,
        pt_paddr: u64,
        ack: usize = 0,
        returned: bool = false,

        fn reachable(self: Record) bool {
            if (self.root.* & 1 == 0 or self.pdp.* & 1 == 0 or
                self.parent.* & 1 == 0 or self.parent.* & 0x000f_ffff_ffff_f000 != self.pt_paddr) return false;
            if (self.leaf) |entry| return entry.* & 5 == 5 and entry.* & 0x000f_ffff_ffff_f000 == self.paddr;
            return true;
        }
    };
    records: [4096]Record = undefined,
    len: usize = 0,
    sequence: usize = 0,
    returns: usize = 0,
    acknowledgements: [2]usize = .{ 0, 0 },
    cow: ?struct {
        state: *kernel.KernelState,
        free_list: *kernel.FreePageList,
        old_ref: kernel.NativeCowTableRef,
        free_pages: usize,
        checked: *bool,
    } = null,
    // The source must still own its VMA when staged clear reaches the barrier.
    exec_source: ?*kernel.VmaTable = null,

    fn capture(self: *@This()) void {
        self.* = .{};
        for (&spaces, 0..) |*space, si| {
            if (space.cr3 == 0) space.cr3 = @intFromPtr(&space.pml4);
            var pt_it = space.pt_store.iterator();
            while (pt_it.next()) |slot| {
                const desc = space.pt_store.descriptor(slot).?;
                if (desc.page == null or desc.pml4 >= 256 or desc.pdp >= 512 or desc.pd >= 512) continue;
                const pdp: *[512]u64 = @ptrFromInt(space.pml4[desc.pml4] & 0x000f_ffff_ffff_f000);
                const pd: *[512]u64 = @ptrFromInt(pdp[desc.pdp] & 0x000f_ffff_ffff_f000);
                const record = Record{
                    .kind = .pt,
                    .space = si,
                    .cr3 = space.cr3,
                    .slot = slot,
                    .va = (@as(u64, desc.pml4) << 39) | (@as(u64, desc.pdp) << 30) | (@as(u64, desc.pd) << 21),
                    .paddr = @intFromPtr(desc.page.?),
                    .pt_paddr = @intFromPtr(desc.page.?),
                    .root = &space.pml4[desc.pml4],
                    .pdp = &pdp[desc.pdp],
                    .parent = &pd[desc.pd],
                    .leaf = null,
                };
                self.records[self.len] = record;
                self.len += 1;
                for (desc.page.?, 0..) |*entry, page_index| {
                    if (entry.* & 5 != 5) continue;
                    var data = record;
                    data.kind = .data;
                    data.va += page_index * 4096;
                    data.paddr = entry.* & 0x000f_ffff_ffff_f000;
                    data.leaf = entry;
                    self.records[self.len] = data;
                    self.len += 1;
                }
            }
        }
        @import("memory/free_page_list.zig").ReturnProbe.before_publish = observeDataReturn;
    }

    fn flushed(self: *@This(), principal: kernel.PrincipalId, va: u64, bytes: usize) void {
        const si = kernel.processIndexFromPrincipal(principal).?;
        self.sequence += 1;
        self.acknowledgements[si] += 1;
        if (self.exec_source) |source| {
            if (si == 1) std.debug.assert(source.active_count != 0); // exec ownership before ACK
        }
        // Leaf ACKs only cover their requested pages. A detached table needs
        // the full user-context request, independent of the leaf range.
        for (self.records[0..self.len]) |*record| {
            if (record.returned or record.space != si or record.cr3 != spaces[si].cr3) continue;
            const full = va == 4096 and bytes == (1 << 47) - 4096;
            const covered = if (record.kind == .pt) full else full or (record.va >= va and record.va - va < bytes);
            if (covered and !record.reachable()) record.ack = self.sequence;
        }
    }

    fn returning(self: *@This(), pa: u64, pages: usize, kind: Kind) void {
        for (self.records[0..self.len]) |*record| {
            if (record.kind != kind or record.paddr < pa or record.paddr >= pa + pages * 4096) continue;
            std.debug.assert(!record.returned);
            std.debug.assert(record.ack != 0); // return requires this CR3's completed withdrawal
            std.debug.assert(!record.reachable());
            record.returned = true;
            self.returns += 1;
        }
        self.sequence += 1;
    }
};
var retirement: RetirementOrder = .{};
fn observeDataReturn(pa: u64, pages: usize) void {
    retirement.returning(pa, pages, .data);
}

var flushes: usize = 0;
var table_retire_hooks: usize = 0;
var expect_full_context: bool = false;
var translations: usize = 0;
var fail_translation: usize = 0;
var reclaim_flush_first: ?usize = null;

const addresses = @import("memory/addresses.zig");

fn translate(address: addresses.KernelVirtualAddress) ?addresses.PhysicalAddress {
    translations += 1;
    if (translations == fail_translation) return null;
    std.debug.assert(address.toInt() & 4095 == 0);
    return .fromInt(address.toInt());
}

fn borrowHostTable(address: addresses.PhysicalAddress) ?*const [512]u64 {
    // This fixture encodes host pointers as fake PTE physical addresses;
    // it must not claim that host allocations inhabit the kernel identity map.
    if (address.toInt() == 0 or address.toInt() & 4095 != 0) return null;
    return @ptrFromInt(address.toInt());
}
fn seed(page: []u64) void {
    @memset(page, 0);
}
fn flushPage(principal: kernel.PrincipalId, va: u64) void {
    flushes += 1;
    retirement.flushed(principal, va & ~@as(u64, 4095), 4096);
}
var shared_ack_check: ?struct { state: *kernel.KernelState, ref: kernel.NativeVmoRef, pa: u64 } = null;
var late_dirty_leaf: ?*u64 = null;
fn flushRange(principal: kernel.PrincipalId, va: u64, bytes: usize) void {
    if (late_dirty_leaf) |leaf| leaf.* |= 1 << 6;
    if (shared_ack_check) |check| std.debug.assert(check.state.nativeVmoPagePaddr(check.ref, 0) == check.pa);
    if (expect_full_context) std.debug.assert(va == 4096 and bytes == (1 << 47) - 4096);
    if (g3_retirement) |probe| probe.acknowledge(principal);
    flushes += 1;
    if (teardown_check) |check| {
        std.debug.assert(pt_live_pages == check.pages);
        std.debug.assert(std.mem.allEqual(u64, spaces[check.index].pml4[0..256], 0));
        std.debug.assert(va == 4096 and bytes == (1 << 47) - 4096);
    }
    if (reclaim_flush_first) |first| {
        std.debug.assert(va == 4096 and bytes == (1 << 47) - 4096);
        // All parents are gone, but no storage is reusable before this
        // synchronous shootdown callback returns.
        std.debug.assert(usedPtSlots() == 512);
        for (first..512) |slot| {
            std.debug.assert(spaces[0].pdPage(0).*[slot] == 0);
            std.debug.assert(spaces[0].ptPdIndex(slot).* == slot);
        }
    }
    if (retirement.cow) |check| {
        std.debug.assert(!check.state.nativeCowTableIsUnique(check.old_ref));
        std.debug.assert(check.free_list.len == check.free_pages);
        std.debug.assert(vm.lookupUserMappedPaddrForVa(owner, base) == null);
        check.checked.* = true;
    }
    retirement.flushed(principal, va, bytes);
}
fn retirePageTables(principal: kernel.PrincipalId) void {
    table_retire_hooks += 1;
    // The synchronous hook observes detached descriptors still assigned and
    // pending; only after it returns may releasePageDetached recycle them.
    var pending: usize = 0;
    const target = &spaces[kernel.processIndexFromPrincipal(principal).?];
    var pt_it = target.pt_store.iterator();
    while (pt_it.next()) |_| {
        if (pt_it.current.?.retire_pending) pending += 1;
    }
    var pd_it = target.pd_store.iterator();
    while (pd_it.next()) |_| {
        if (pd_it.current.?.retire_pending) pending += 1;
    }
    var pdp_it = target.pdp_store.iterator();
    while (pdp_it.next()) |_| {
        if (pdp_it.current.?.retire_pending) pending += 1;
    }
    std.debug.assert(pending != 0);
    flushRange(principal, 4096, (1 << 47) - 4096);
}
var discard_notify_count: usize = 0;
var discard_expected_leaf: ?*u64 = null;
fn discardBeforeRetirement(_: kernel.PrincipalId, _: u64, _: u64) void {
    if (discard_expected_leaf) |leaf| {
        std.debug.assert(leaf.* & 1 != 0);
        std.debug.assert(flushes == 0);
        discard_notify_count += 1;
    }
}
fn init() void {
    cleanup();
    discard_expected_leaf = null;
    discard_notify_count = 0;
    for (&spaces) |*space| {
        @import("memory/address_space.zig").initializeUserAddressSpaceStorage(space);
        space.lock_state = .{};
    }
    pt_alloc_calls = 0;
    pt_fail_at = 0;
    teardown_check = null;
    table.initializeFreshStorage(&spaces);
    flushes = 0;
    late_dirty_leaf = null;
    table_retire_hooks = 0;
    translations = 0;
    fail_translation = 0;
    reclaim_flush_first = null;
    retirement.cow = null;
    vm.init(.{
        .pt_allocator = ptAllocator(),
        .user_spaces = &table,
        .four_gib = 1 << 32,
        .physical_map_limit = 1 << 52,
        .user_low_va = 4096,
        .user_top_va = 1 << 47,
        .dynamic_map_base_va = base,
        .dynamic_map_end_va = base + (1 << 30),
        .user_va = 0x400000,
        .user_stack_page_va = 0x500000,
        .canonical_user_limit_exclusive = 1 << 47,
        .page_entries = 512,
        .page_addr_mask = 0x000f_ffff_ffff_f000,
        .page_present = 1,
        .page_rw = 2,
        .page_user = 4,
        .page_ps = 128,
        .page_nx = @as(u64, 1) << 63,
        .flush_user_tlb_for_principal_va = flushPage,
        .flush_user_tlb_for_principal_range = flushRange,
        .retire_user_page_tables_for_principal = retirePageTables,
        .before_pte_retirement = discardBeforeRetirement,
        .kernel_pointer_paddr = translate,
        .seed_user_pml4_with_kernel = seed,
    });
}

test "MMIO overlay dirty collection flushes only cleared bits and retains late writes" {
    init();
    defer cleanup();
    defer late_dirty_leaf = null;
    const space = &spaces[0];
    const slot = vm.ensureUserPtSlotForPd(space, 1, 0, 0).?;
    const leaves = space.ptPage(slot);
    const dirty: u64 = 1 << 6;
    leaves[0] = physical | 7;
    leaves[1] = (physical + 4096) | 7;
    leaves[2] = dirty; // Software state in an absent entry is outside the harvest.
    const Visitor = struct {
        seen: *u64,
        pub fn record(self: @This(), page: u64, _: u64) void {
            self.seen.* |= @as(u64, 1) << @intCast(page);
        }
    };
    var seen: u64 = 0;
    vm.lockAllVmTransactions();
    defer vm.unlockAllVmTransactions();
    try std.testing.expect(vm.collectUserPteDirty(owner, base, 3 * 4096, 0, Visitor{ .seen = &seen }));
    try std.testing.expectEqual(@as(usize, 0), flushes);
    try std.testing.expectEqual(@as(u64, 0), seen);
    try std.testing.expectEqual(dirty, leaves[2]);

    leaves[0] |= dirty;
    late_dirty_leaf = &leaves[1];
    try std.testing.expect(vm.collectUserPteDirty(owner, base, 3 * 4096, 0, Visitor{ .seen = &seen }));
    try std.testing.expectEqual(@as(usize, 1), flushes);
    try std.testing.expectEqual(@as(u64, 3), seen);
    try std.testing.expectEqual(@as(u64, 0), leaves[0] & dirty);
    try std.testing.expectEqual(dirty, leaves[1] & dirty);
}

test "MMIO overlay PT storage accessors grow without moving existing pages" {
    init();
    defer cleanup();
    const space = &spaces[0];
    const read_only: *const vm.UserAddressSpace = space;
    try std.testing.expectEqual(@as(usize, 0), read_only.ptCapacity());
    const first_slot = vm.ensureUserPtSlotForPd(space, 1, 0, 0).?;
    const first_page = space.ptPage(first_slot);
    writeFixturePte(space, first_slot, 7, 23);
    for (1..65) |pd| _ = vm.ensureUserPtSlotForPd(space, 1, 0, pd).?;
    try std.testing.expectEqual(std.mem.alignForward(usize, 65, pt_storage.slots_per_bank), read_only.ptCapacity());
    try std.testing.expectEqual(first_page, space.ptPage(first_slot));
    try std.testing.expectEqual(@as(u64, 23), read_only.ptPage(first_slot)[7]);
    comptime {
        std.debug.assert(@typeInfo(@TypeOf(read_only.ptPage(0))).pointer.is_const);
        std.debug.assert(@typeInfo(@TypeOf(read_only.ptPdIndex(0))).pointer.is_const);
        std.debug.assert(!@typeInfo(@TypeOf(space.ptPage(0))).pointer.is_const);
    }
    try std.testing.expectEqual(@as(?usize, 65), read_only.firstFreePtSlot());
    // Metadata-only free slots need not already own a PT page.
    try std.testing.expect(space.pt_store.descriptor(65).?.page == null);
}

test "MMIO overlay dynamic PTs cross 64 and 512 with one acknowledged retirement" {
    for ([_]usize{ 65, 513, 640 }) |count| {
        init();
        defer cleanup();
        for (0..count) |i| {
            const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, i / 512, i % 512).?;
            writeFixturePte(&spaces[0], slot, 0, physical | 7);
        }
        try std.testing.expectEqual(count, usedPtSlots());
        const metadata_pages = (count + pt_storage.slots_per_bank - 1) / pt_storage.slots_per_bank;
        try std.testing.expectEqual(count + metadata_pages + 6 + (count + 511) / 512, pt_live_pages);
        retirement.capture();
        try std.testing.expect(vm.unmapPresentRemoteUserRegion(owner, base, count * (1 << 21)));
        try std.testing.expectEqual(@as(usize, 0), usedPtSlots());
        try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
        try std.testing.expectEqual(@as(usize, 1), flushes);
        // Freed slots are reused and lazily acquire new bodies, not new banks.
        try std.testing.expectEqual(@as(usize, 0), spaces[0].ptCapacity());
        try std.testing.expectEqual(@as(?usize, 0), vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0));
        try std.testing.expectEqual(pt_storage.slots_per_bank, spaces[0].ptCapacity());
        try std.testing.expectEqual(@as(usize, 9), pt_live_pages);
    }
}

test "MMIO overlay PT lookup distinguishes tuples holes and reused bank boundaries" {
    init();
    defer cleanup();
    const space = &spaces[0];
    for (0..513) |i| {
        const slot = vm.ensureUserPtSlotForPd(space, 1, i / 512, i % 512).?;
        writeFixturePte(space, slot, 0, (physical + i * 4096) | 7);
    }
    // The same PD number in another PML4 must not alias either PDP's slot.
    const other = vm.ensureUserPtSlotForPd(space, 2, 0, 0).?;
    writeFixturePte(space, other, 0, (physical + 0x800000) | 7);
    const before_alloc = pt_alloc_calls;
    for ([_]usize{ 0, 63, 64, 511, 512 }) |i| {
        const va = base + (i << 21);
        try std.testing.expectEqual(@as(?u64, physical + i * 4096), vm.lookupUserMappedPaddrForVa(owner, va));
    }
    try std.testing.expectEqual(@as(?u64, physical + 0x800000), vm.lookupUserMappedPaddrForVa(owner, 2 << 39));
    try std.testing.expectEqual(before_alloc, pt_alloc_calls);

    // Each missing index independently makes a descriptor unavailable.
    const entry = space.pt_store.descriptor(64).?;
    for ([_]*u16{ &entry.pml4, &entry.pdp, &entry.pd }) |index| {
        const saved = index.*;
        index.* = vm.UserAddressSpace.no_pd_index;
        try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, base + (64 << 21)));
        index.* = saved;
    }
    const retired_va = base + (63 << 21);
    try std.testing.expect(vm.unmapPresentRemoteUserRegion(owner, retired_va, 1 << 21));
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, retired_va));
    const capacity = space.ptCapacity();
    const reused = vm.ensureUserPtSlotForPd(space, 2, 1, 63).?;
    try std.testing.expectEqual(@as(usize, 63), reused);
    try std.testing.expectEqual(capacity, space.ptCapacity());
    writeFixturePte(space, reused, 0, (physical + 0x900000) | 7);
    try std.testing.expectEqual(@as(?u64, physical + 0x900000), vm.lookupUserMappedPaddrForVa(owner, (2 << 39) + (1 << 30) + (63 << 21)));
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, retired_va));
    for ([_][3]usize{ .{ 256, 0, 0 }, .{ 1, 512, 0 }, .{ 1, 0, 512 }, .{ 0xffff, 0xffff, 0xffff } }) |indices|
        try std.testing.expectEqual(@as(?usize, null), vm.ensureUserPtSlotForPd(space, indices[0], indices[1], indices[2]));
}

test "MMIO overlay dynamic PT clear and exec detach before storage return" {
    init();
    defer cleanup();
    const target = kernel.processPrincipalFromIndex(1).?;
    // The source must survive replacement of the destination, including a
    // page beyond the former 512-table limit.
    for (0..513) |i| {
        const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, i / 512, i % 512).?;
        writeFixturePte(&spaces[0], slot, 0, physical | 7);
    }
    const last = spaces[0].ptPage(512);
    _ = vm.ensureUserPtSlotForPd(&spaces[1], 2, 0, 0).?;
    writeFixturePte(&spaces[1], 0, 0, (physical + 4096) | 7);
    spaces[1].cr3 = @intFromPtr(&spaces[1].pml4);
    const old_target_page = spaces[1].ptPage(0);
    const old_target_pml4 = spaces[1].pml4;
    const initial_pages = pt_live_pages;
    const initial_flushes = flushes;
    fail_translation = translations + 1;
    try std.testing.expectError(error.InvalidState, vm.cloneAddressSpaceMetadataForFork(owner, target));
    try std.testing.expectEqual(initial_pages, pt_live_pages);
    try std.testing.expectEqual(initial_flushes, flushes);
    try std.testing.expectEqual(old_target_page, spaces[1].ptPage(0));
    try std.testing.expectEqualSlices(u64, &old_target_pml4, &spaces[1].pml4);
    fail_translation = 0;
    teardown_check = .{ .index = 1, .pages = pt_live_pages + 1 }; // Prepared replacement PDP.
    retirement.capture();
    try vm.cloneAddressSpaceMetadataForFork(owner, target);
    teardown_check = null;
    try std.testing.expectEqual(initial_pages - 6, pt_live_pages);
    try std.testing.expectEqual(@as(usize, 0), spaces[1].ptCapacity());
    try std.testing.expectEqual(last, spaces[0].ptPage(512));
    try std.testing.expectEqual(@as(u64, physical | 7), last[0]);
    try std.testing.expect(spaces[1].pml4[0] != 0);
    spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
    teardown_check = .{ .index = 0, .pages = pt_live_pages };
    retirement.capture();
    vm.clearUserAddressSpace(owner);
    teardown_check = null;
    try std.testing.expectEqual(@as(usize, 3), pt_live_pages); // Destination empty PDP.
    vm.clearUserAddressSpace(target);
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
    try std.testing.expectEqual(@as(usize, 0), spaces[0].ptCapacity());
}

test "MMIO overlay dynamic PT journal grows beyond 638 new tables" {
    for ([_]usize{ 637, 638, 1025 }) |count| {
        init();
        defer cleanup();
        try std.testing.expect(vm.mapUserMmioOverlay(owner, base, physical, count * (1 << 21), .{ .read = true }));
        try std.testing.expectEqual(count, usedPtSlots());
        try std.testing.expect(vm.unmapUserMmioOverlay(owner, base, physical, count * (1 << 21)));
        try noTables();
        try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
    }
}

test "MMIO overlay COW invalidates before releasing shared dirty backing" {
    var backing = try @import("memory/physical_access_test.zig").BackingSet.initMixed(&.{.{ .first = physical, .pages = 16 }});
    defer backing.deinit();
    init();
    defer cleanup();
    const runtime_storage = try std.testing.allocator.alignedAlloc(u8, .fromByteUnits(4096), kernel.runtimeStorageBytes());
    defer std.testing.allocator.free(runtime_storage);
    try std.testing.expect(kernel.initRuntimeStorage(runtime_storage));
    const state = try std.testing.allocator.create(kernel.KernelState);
    defer std.testing.allocator.destroy(state);
    try state.initFromDetectedRegionsInPlace(1);
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    state.invocation_test_allocator = invocation_allocator.interface();
    var free_list = kernel.FreePageList{};
    try free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = (physical) + (16) * 4096 }});
    try free_list.seedContiguousRange(physical, 16);
    _ = try state.createAnonymousVmaWithPages(owner, base, 4096, .{ .read = true, .write = true }, .{ .read = true, .write = true }, .{ .private = true, .anonymous = true, .fork_cow = true }, &free_list);
    const source = try state.allocPhysicalPage(&free_list);
    const vmo = state.vmaEntryForVaConst(owner, base).?.vmo;
    _ = try state.resolveOrInstallNativeVmoPage(vmo, 0, source.paddr, &free_list);
    const pristine = state.nativeVmaInitialMapping(owner, base).?.paddr;
    const pristine_free = free_list.len;
    try state.setVmaProtRange(owner, base, 4096, .{});
    try std.testing.expectEqual(pristine, state.nativeVmaInitialMapping(owner, base).?.paddr);
    try std.testing.expectEqual(pristine_free, free_list.len);
    try state.setVmaProtRange(owner, base, 4096, .{ .read = true, .write = true });
    const initial = state.ensureNativeVmaCowMappingLockedSlow(owner, base, true, false, &free_list) orelse return error.TestUnexpectedResult;
    // G1 preserves the existing permission-policy difference: direct dirty
    // mapping uses table uniqueness, while prepared read mapping uses flags.
    try std.testing.expect(state.nativeVmaInitialMapping(owner, base).?.prot.write);
    const dirty_ready = state.prepareNativeVmaFaultMapping(owner, base, false, false);
    try std.testing.expect(dirty_ready.kind == .ready);
    try std.testing.expectEqual(initial.paddr, dirty_ready.mapping.paddr);
    try std.testing.expect(!dirty_ready.mapping.prot.write);
    const old_ref = state.vmaEntryForVaConst(owner, base).?.cow_table;
    const child = kernel.processPrincipalFromIndex(1).?;
    const before_fork = free_list.len;
    try state.cloneVmaTableForFork(owner, child);
    state.markForkCowVmasCommitted(owner);
    try std.testing.expectEqual(before_fork, free_list.len);
    try std.testing.expect(!state.dirtyCowMappingProt(state.vmaEntryForVaConst(child, base).?).write);
    try std.testing.expect(!state.nativeVmaInitialMapping(owner, base).?.prot.write);
    try std.testing.expect(state.prepareNativeVmaCowMapping(owner, base, true, false).kind == .locked_slow_path);
    try std.testing.expectEqual(initial.paddr, state.entryDirtyPagePaddr(state.vmaEntryForVaConst(child, base).?, base).?);
    try std.testing.expect(vm.mapLazyUserPaddrsWithProt(owner, base, &.{initial.paddr}, .{ .read = true }));
    retirement.capture();
    var checked = false;
    retirement.cow = .{ .state = state, .free_list = &free_list, .old_ref = old_ref, .free_pages = free_list.len, .checked = &checked };
    defer retirement.cow = null;
    try std.testing.expect(vm.lockAddressSpace(owner));
    const mapping = @import("user_copy.zig").resolveNativeVmaCowMappingWithAddressSpaceLocked(state, &free_list, owner, base, true, false);
    vm.unlockAddressSpace(owner);
    retirement.cow = null;
    try std.testing.expect(checked);
    const resolved = mapping orelse return error.TestUnexpectedResult;
    try std.testing.expect(resolved.paddr != initial.paddr);
    try std.testing.expect(resolved.prot.write);
    try std.testing.expectEqual(@as(u64, 0), resolved.invalidate_size_bytes);
    try std.testing.expect(state.nativeCowTableIsUnique(old_ref));
    try std.testing.expectEqual(before_fork - 1, free_list.len);
    // Residency survives PTE protection withdrawal: both pristine VMO backing
    // above and this private dirty/COW page retain their owning references.
    try state.setVmaProtRange(owner, base, 4096, .{});
    try std.testing.expectEqual(resolved.paddr, state.entryDirtyPagePaddr(state.vmaEntryForVaConst(owner, base).?, base).?);
    try std.testing.expectEqual(before_fork - 1, free_list.len);
    try state.setVmaProtRange(owner, base, 4096, .{ .read = true, .write = true });
    try std.testing.expectEqual(resolved.paddr, state.nativeVmaInitialMapping(owner, base).?.paddr);
    state.releasePrincipalNativeMemory(owner, &free_list);
    state.releasePrincipalNativeMemory(child, &free_list);
    try std.testing.expectEqual(@as(usize, 16), free_list.len);
}

fn usedPtSlots() usize {
    return usedSlots(&spaces[0].pt_store);
}
fn usedSlots(store: *const pt_storage.Store) usize {
    var count: usize = 0;
    var it = store.iterator();
    while (it.next()) |slot| count += @intFromBool(store.descriptorConst(slot).?.pml4 != vm.UserAddressSpace.no_pd_index);
    return count;
}

test "MMIO overlay failure PT accounting distinguishes live empty and supervisor tables" {
    init();
    defer cleanup();
    try std.testing.expectEqual(vm.UserPtUsage{}, vm.userPtUsage(&spaces[0]));
    for (0..5) |pd| _ = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, pd).?;
    // Nonpresent, supervisor-only, user-only, mixed, and zero respectively. Nonpresent
    // entries and stale bytes in an unassigned slot must not count as live.
    writeFixturePte(&spaces[0], 0, 0, physical | 4);
    writeFixturePte(&spaces[0], 1, 0, physical | 3);
    writeFixturePte(&spaces[0], 2, 0, physical | 5);
    writeFixturePte(&spaces[0], 3, 0, physical | 7);
    writeFixturePte(&spaces[0], 3, 1, (physical + 4096) | 3);
    _ = spaces[0].pt_store.ensurePage(5, ptAllocator()).?;
    spaces[0].ptPage(5).*[0] = physical | 7;
    const before = try snapshot();
    defer destroySnapshot(before);
    try std.testing.expectEqual(vm.UserPtUsage{
        .used = 5,
        .empty = 1,
        .user_tables = 2,
        .supervisor_only = 1,
        .nonpresent_tables = 1,
        .user_entries = 2,
        .supervisor_entries = 2,
        .nonpresent_entries = 1,
    }, vm.userPtUsage(&spaces[0]));
    try unchanged(before);
    try std.testing.expectEqual(@as(usize, 0), flushes);
}
fn noTables() !void {
    try std.testing.expectEqual(@as(usize, 0), usedPtSlots());
    try std.testing.expectEqual(@as(usize, 0), usedSlots(&spaces[0].pd_store));
    try std.testing.expectEqual(@as(usize, 0), usedSlots(&spaces[0].pdp_store));
}
const SnapshotPt = struct {
    pml4: u16,
    pdp: u16,
    pd: u16,
    address: usize,
    data: [512]u64,
};
const Snapshot = struct { reservations: []vm.UserAddressSpace.Reservation, space: vm.UserAddressSpace, pts: []SnapshotPt, pds: []SnapshotPt, pdps: []SnapshotPt };
fn snapshotReservations() ![]vm.UserAddressSpace.Reservation {
    const records = try std.testing.allocator.alloc(vm.UserAddressSpace.Reservation, @intCast(spaces[0].reservations.live));
    var iterator = spaces[0].reservations.iterator();
    for (records) |*record| record.* = iterator.next().?.value.*;
    return records;
}
fn unchangedReservations(before: []const vm.UserAddressSpace.Reservation) !void {
    const after = try snapshotReservations();
    defer std.testing.allocator.free(after);
    try std.testing.expectEqualDeep(before, after);
}
fn snapshotStore(store: *const pt_storage.Store) ![]SnapshotPt {
    const result = try std.testing.allocator.alloc(SnapshotPt, store.capacity());
    for (result, 0..) |*item, slot| {
        const entry = store.descriptorConst(slot) orelse {
            item.* = .{ .pml4 = 0xffff, .pdp = 0xffff, .pd = 0xffff, .address = 0, .data = @splat(0) };
            continue;
        };
        item.* = .{ .pml4 = entry.pml4, .pdp = entry.pdp, .pd = entry.pd, .address = if (entry.page) |page| @intFromPtr(page) else 0, .data = if (entry.page) |page| page.* else @splat(0) };
    }
    return result;
}
fn snapshot() !*Snapshot {
    const copy = try std.testing.allocator.create(Snapshot);
    errdefer std.testing.allocator.destroy(copy);
    copy.reservations = try snapshotReservations();
    errdefer std.testing.allocator.free(copy.reservations);
    copy.space = spaces[0];
    copy.pts = try snapshotStore(&spaces[0].pt_store);
    errdefer std.testing.allocator.free(copy.pts);
    copy.pds = try snapshotStore(&spaces[0].pd_store);
    errdefer std.testing.allocator.free(copy.pds);
    copy.pdps = try snapshotStore(&spaces[0].pdp_store);
    return copy;
}
fn destroySnapshot(copy: *Snapshot) void {
    std.testing.allocator.free(copy.reservations);
    std.testing.allocator.free(copy.pts);
    std.testing.allocator.free(copy.pds);
    std.testing.allocator.free(copy.pdps);
    std.testing.allocator.destroy(copy);
}
fn unchangedStore(before: []const SnapshotPt, store: *const pt_storage.Store) !void {
    for (before, 0..) |item, slot| {
        if (item.address == 0 and item.pml4 == 0xffff) continue;
        const entry = store.descriptorConst(slot) orelse return error.TestUnexpectedResult;
        try std.testing.expectEqual(item.pml4, entry.pml4);
        try std.testing.expectEqual(item.pdp, entry.pdp);
        try std.testing.expectEqual(item.pd, entry.pd);
        try std.testing.expectEqual(item.address, if (entry.page) |page| @intFromPtr(page) else @as(usize, 0));
        if (entry.page) |page| try std.testing.expectEqualSlices(u64, &item.data, page);
    }
    var it = store.iterator();
    while (it.next()) |slot| {
        if (slot < before.len and before[slot].address != 0) continue;
        const entry = store.descriptorConst(slot).?;
        try std.testing.expectEqual(@as(u16, 0xffff), entry.pml4);
        try std.testing.expect(entry.page == null);
    }
}
fn unchanged(copy: *const Snapshot) !void {
    // Snapshot all three levels: a shallow Store copy cannot detect writes to
    // the now out-of-line parent tables. Empty metadata may shrink on rollback.
    var before = copy.space;
    var after = spaces[0];
    if (@import("sync/lock_diagnostics.zig").enabled) {
        try std.testing.expect(!after.lock_state.diagnostic_record.linked);
        before.lock_state.diagnostic_record = .{};
        after.lock_state.diagnostic_record = .{};
    }
    inline for (.{ "pt_store", "pd_store", "pdp_store", "scratch_store", "reservations", "reservation_draft" }) |field| {
        @field(before, field) = .{};
        @field(after, field) = .{};
    }
    try std.testing.expectEqualDeep(before, after);
    try unchangedReservations(copy.reservations);
    try unchangedStore(copy.pts, &spaces[0].pt_store);
    try unchangedStore(copy.pds, &spaces[0].pd_store);
    try unchangedStore(copy.pdps, &spaces[0].pdp_store);
}

fn fillFaultPtSlots(count: usize) !void {
    for (0..count) |pd| {
        const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, pd) orelse
            return error.TestUnexpectedResult;
        writeFixturePte(&spaces[0], slot, 0, physical | 7);
    }
}

test "user fault pressure retires only zero PTs after shootdown and preserves reservations" {
    init();
    defer cleanup();
    try fillFaultPtSlots(512);
    for (501..512) |slot| writeFixturePte(&spaces[0], slot, 0, 0);
    writeFixturePte(&spaces[0], 0, 0, physical | 3); // Supervisor only.
    writeFixturePte(&spaces[0], 1, 0, physical | 4); // Nonpresent, nonzero.
    writeFixturePte(&spaces[0], 2, 1, (physical + 4096) | 3); // Mixed.
    try std.testing.expect(vm.reserveUserMapping(owner, base, 2, .linear_region, true));
    const reservations = try snapshotReservations();
    defer std.testing.allocator.free(reservations);
    const generation = spaces[0].reservation_generation;
    const pd_used = spaces[0].pd_page_used_len;
    const pdp_used = spaces[0].pdp_page_used_len;
    const target = base + (1 << 30);
    try std.testing.expect(vm.lockAddressSpace(owner));
    defer vm.unlockAddressSpace(owner);
    reclaim_flush_first = 501;
    vm.reclaimEmptyUserPtSlotsForFaultWithAddressSpaceLocked(owner, target);
    reclaim_flush_first = null;
    try std.testing.expectEqual(@as(usize, 1), flushes);
    try std.testing.expectEqual(@as(usize, 501), usedPtSlots());
    try std.testing.expectEqual(@as(u64, physical | 3), spaces[0].ptPage(0).*[0]);
    try std.testing.expectEqual(@as(u64, physical | 4), spaces[0].ptPage(1).*[0]);
    try std.testing.expectEqual(@as(u64, physical | 7), spaces[0].ptPage(2).*[0]);
    try std.testing.expectEqual(@as(u64, (physical + 4096) | 3), spaces[0].ptPage(2).*[1]);
    try std.testing.expectEqual(pd_used, spaces[0].pd_page_used_len);
    try std.testing.expectEqual(pdp_used, spaces[0].pdp_page_used_len);
    try unchangedReservations(reservations);
    try std.testing.expectEqual(generation, spaces[0].reservation_generation);
    try std.testing.expect(vm.mapLazyUserPaddrsWithProt(owner, target, &.{physical + 8192}, .{ .read = true, .write = true }));
    try std.testing.expectEqual(@as(?u64, physical + 8192), vm.lookupUserMappedPaddrForVa(owner, target));
    try std.testing.expectEqual(@as(usize, 502), usedPtSlots());
}

test "user fault PT pressure fast paths and reentry do not alter prepared tables" {
    for (0..4) |mode| {
        init();
        defer cleanup();
        try fillFaultPtSlots(if (mode == 0) 511 else 512);
        writeFixturePte(&spaces[0], 0, 0, 0);
        // A formerly full table with a free slot also needs no reclamation.
        if (mode == 1) spaces[0].ptPdIndex(511).* = vm.UserAddressSpace.no_pd_index;
        try std.testing.expect(vm.lockAddressSpace(owner));
        defer vm.unlockAddressSpace(owner);
        if (mode == 3) try std.testing.expect(vm.lockAddressSpace(owner));
        defer if (mode == 3) vm.unlockAddressSpace(owner);
        const before = try snapshot();
        defer destroySnapshot(before);
        const before_translations = translations;
        vm.reclaimEmptyUserPtSlotsForFaultWithAddressSpaceLocked(owner, if (mode == 2) base else base + (1 << 30));
        try unchanged(before);
        try std.testing.expectEqual(@as(usize, 0), flushes);
        try std.testing.expectEqual(before_translations, translations);
    }
}

test "user fault PT pressure preserves full live tables and unproven parent links" {
    for (0..5) |mode| {
        init();
        defer cleanup();
        try fillFaultPtSlots(512);
        if (mode != 0) {
            writeFixturePte(&spaces[0], 511, 0, 0);
            switch (mode) {
                1 => spaces[0].pdPage(0).*[511] = 0,
                2 => spaces[0].pdPage(0).*[511] |= 128,
                3 => spaces[0].pdPage(0).*[511] = physical | 7,
                4 => fail_translation = translations + 1,
                else => unreachable,
            }
        }
        try std.testing.expect(vm.lockAddressSpace(owner));
        defer vm.unlockAddressSpace(owner);
        const before = try snapshot();
        defer destroySnapshot(before);
        vm.reclaimEmptyUserPtSlotsForFaultWithAddressSpaceLocked(owner, base + (1 << 30));
        try unchanged(before);
        try std.testing.expectEqual(@as(usize, 0), flushes);
    }
}

test "MMIO overlay sparse 128 GiB unmap retains admission policy and retires PTs" {
    init();
    defer cleanup();
    const size: u64 = 128 << 30;
    const middle = base + size / 2;
    for ([_]u64{ base, middle, base + size - 4096 }) |va|
        try std.testing.expect(vm.mapUserMmioOverlay(owner, va, physical, 4096, .{ .read = true }));
    const supervisor_slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 1, 0).?;
    writeFixturePte(&spaces[0], supervisor_slot, 0, physical | 3);
    try std.testing.expect(vm.unmapPresentUserLinearRegionSplitSlotsRequired(owner, base, size) == null);
    const before = try snapshot();
    defer destroySnapshot(before);
    const before_flushes = flushes;
    try std.testing.expect(!vm.unmapPresentUserLinearRegion(owner, base, size));
    try unchanged(before);
    try std.testing.expectEqual(before_flushes, flushes);
    try std.testing.expect(vm.unmapPresentVmaSourceSplitSlotsRequired(owner, base, size) == null);
    try std.testing.expect(vm.unmapPresentRemoteUserRegionSplitSlotsRequired(owner, base, size) == null);
    try std.testing.expect(!vm.unmapPresentVmaSource(owner, base, size));
    try std.testing.expect(!vm.unmapPresentRemoteUserRegion(owner, base, size));
    try unchanged(before);
    writeFixturePte(&spaces[0], supervisor_slot, 0, 0);
    try std.testing.expectEqual(@as(?usize, 0), vm.unmapPresentVmaSourceSplitSlotsRequired(owner, base, size));
    try std.testing.expect(vm.unmapPresentVmaSource(owner, base, size));
    try std.testing.expectEqual(@as(usize, 0), usedPtSlots());
}

test "MMIO overlay ordinary empty unmap skips only unchanged translations" {
    init();
    defer cleanup();
    // No PT exists for this untouched range.
    const reservation_count = spaces[0].reservations.live;
    try std.testing.expect(vm.reserveUserMapping(owner, base, 1, .linear_region, true));
    try std.testing.expect(vm.unmapPresentUserLinearRegion(owner, base, 4096));
    try std.testing.expectEqual(@as(usize, 0), flushes);
    try std.testing.expectEqual(reservation_count, spaces[0].reservations.live);
    // A hole in a live PT must leave its adjacent mapping intact.
    try std.testing.expect(vm.mapUserMmioOverlay(owner, base + 4096, physical, 4096, .{ .read = true }));
    flushes = 0;
    try std.testing.expect(vm.unmapPresentUserLinearRegion(owner, base, 4096));
    try std.testing.expectEqual(@as(usize, 0), flushes);
    try std.testing.expectEqual(@as(?u64, physical), vm.lookupUserMappedPaddrForVa(owner, base + 4096));
    // A mixed hole/present span changes a leaf and retires its last PT.
    try std.testing.expect(vm.unmapPresentUserLinearRegion(owner, base, 8192));
    try std.testing.expectEqual(@as(usize, 1), flushes);
    try std.testing.expectEqual(@as(usize, 0), usedPtSlots());
    try std.testing.expect(vm.unmapPresentUserLinearRegion(owner, base, 8192));
    try std.testing.expectEqual(@as(usize, 1), flushes);
}

test "MMIO overlay ordinary unmap flushes empty PT retirement alone" {
    init();
    defer cleanup();
    try std.testing.expect(vm.mapUserMmioOverlay(owner, base, physical, 4096, .{ .read = true }));
    try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(owner, base, 4096));
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, base));
    try std.testing.expectEqual(@as(usize, 1), usedPtSlots());
    flushes = 0;
    try std.testing.expect(vm.unmapPresentVmaSource(owner, base, 4096));
    try std.testing.expectEqual(@as(usize, 1), flushes);
    try std.testing.expectEqual(@as(usize, 0), usedPtSlots());
}

test "MMIO overlay partial removal retains shootdown without PT retirement" {
    for ([_]bool{ false, true }) |overlay| {
        init();
        defer cleanup();
        try std.testing.expect(vm.mapUserMmioOverlay(owner, base, physical, 8192, .{ .read = true }));
        flushes = 0;
        try std.testing.expect(if (overlay)
            vm.unmapUserMmioOverlay(owner, base, physical, 4096)
        else
            vm.unmapPresentUserLinearRegion(owner, base, 4096));
        try std.testing.expectEqual(@as(usize, 1), flushes);
        try std.testing.expectEqual(@as(?u64, physical + 4096), vm.lookupUserMappedPaddrForVa(owner, base + 4096));
        try std.testing.expectEqual(@as(usize, 1), usedPtSlots());
    }
}

test "MMIO overlay page-table retire hook is tables-only and releases after flush" {
    init();
    defer cleanup();
    try std.testing.expect(vm.mapUserMmioOverlay(owner, base, physical, 8192, .{ .read = true }));
    // Removing one leaf keeps its PT: range flush only, no table-retire hook.
    try std.testing.expect(vm.unmapPresentUserLinearRegion(owner, base, 4096));
    try std.testing.expectEqual(@as(usize, 0), table_retire_hooks);
    try std.testing.expectEqual(@as(usize, 1), usedPtSlots());
    // Removing the last leaf detaches the parent.  retirePageTables asserts
    // retire_pending is still assigned while its mock flush is in progress.
    try std.testing.expect(vm.unmapPresentUserLinearRegion(owner, base + 4096, 4096));
    try std.testing.expectEqual(@as(usize, 1), table_retire_hooks);
    try std.testing.expectEqual(@as(usize, 0), usedPtSlots());
}

test "MMIO overlay present PTE blocker iterator rejects unrecorded overlay pages" {
    init();
    defer cleanup();
    try std.testing.expect(vm.mapUserMmioOverlay(owner, base, physical, 4096, .{ .read = true }));
    try std.testing.expect(vm.mapUserMmioOverlay(owner, base + 3 * 4096, physical, 4096, .{ .read = true }));
    var blockers = vm.PresentUserMappingBlockerIterator.init(owner, base, base + 5 * 4096);
    const first = blockers.next().?;
    try std.testing.expectEqual(base, first.start);
    try std.testing.expectEqual(base + 4096, first.end);
    const last = blockers.next().?;
    try std.testing.expectEqual(base + 3 * 4096, last.start);
    try std.testing.expectEqual(base + 4 * 4096, last.end);
    try std.testing.expect(blockers.next() == null);
}

test "MMIO overlay no-op protection preserves range validation and PTEs" {
    init();
    defer cleanup();
    try std.testing.expect(vm.mapTrustedLowPageZeroPaddrsWithProt(owner, 0, &.{physical}, .{ .read = true, .exec = true }));
    const before = try snapshot();
    defer destroySnapshot(before);
    try std.testing.expect(vm.validateUserLinearRegion(owner, base, 4096));
    for ([_][2]u64{
        .{ 0, 4096 },       .{ base + 1, 4096 },         .{ base, 0 },
        .{ 1 << 47, 4096 }, .{ (1 << 47) - 4096, 8192 }, .{ 0xffff_ffff_ffff_f000, 8192 },
    }) |range| {
        try std.testing.expect(!vm.validateUserLinearRegion(owner, range[0], @intCast(range[1])));
    }
    try std.testing.expect(!vm.validateUserLinearRegion(kernel.processPrincipalFromIndex(spaces.len).?, base, 4096));
    try unchanged(before);
    try std.testing.expectEqual(@as(usize, 0), flushes);
}

test "MMIO overlay trusted remap preserves identical PTEs including hardware A/D" {
    init();
    defer cleanup();
    const paddrs = [_]u64{ physical, physical + 4096 };
    const prot: kernel.MapProt = .{ .read = true, .write = true };
    try std.testing.expect(vm.mapTrustedUserPaddrsWithProt(owner, base, &paddrs, prot));
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    spaces[0].ptPage(slot).*[0] |= 1 << 5;
    spaces[0].ptPage(slot).*[1] |= (1 << 5) | (1 << 6);
    const before = try snapshot();
    defer destroySnapshot(before);
    try std.testing.expect(vm.remapTrustedUserPaddrsWithProt(owner, base, &paddrs, prot));
    try unchanged(before);
    try std.testing.expectEqual(@as(usize, 0), flushes);
    // Validate the entire input before the equality fast path or any store.
    try std.testing.expect(!vm.remapTrustedUserPaddrsWithProt(owner, base, &.{ physical + 8192, physical + 1 }, prot));
    try unchanged(before);
    try std.testing.expectEqual(@as(usize, 0), flushes);
}

test "MMIO overlay trusted remap keeps full-range shootdown for every non-AD difference" {
    const prot: kernel.MapProt = .{ .read = true, .write = true };
    // Present, RW, user, PWT, PCD, PAT, physical address, pkey and NX.
    for ([_]u6{ 0, 1, 2, 3, 4, 7, 12, 59, 63 }) |bit| {
        init();
        defer cleanup();
        const paddrs = [_]u64{ physical, physical + 4096 };
        try std.testing.expect(vm.mapTrustedUserPaddrsWithProt(owner, base, &paddrs, prot));
        const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
        const expected = spaces[0].ptPage(slot).*[0..2].*;
        spaces[0].ptPage(slot).*[0] |= (1 << 5) | (1 << 6);
        writeFixturePte(&spaces[0], slot, 1, spaces[0].ptPage(slot).*[1] ^ (@as(u64, 1) << bit));
        try std.testing.expect(vm.remapTrustedUserPaddrsWithProt(owner, base, &paddrs, prot));
        try std.testing.expectEqualSlices(u64, &expected, spaces[0].ptPage(slot).*[0..2]);
        try std.testing.expectEqual(@as(usize, 1), flushes);
    }
    // A missing PT must take the original allocation path, not report a no-op.
    init();
    defer cleanup();
    try std.testing.expect(vm.remapTrustedUserPaddrsWithProt(owner, base, &.{physical}, prot));
    try std.testing.expectEqual(@as(?u64, physical), vm.lookupUserMappedPaddrForVa(owner, base));
    try std.testing.expectEqual(@as(usize, 1), flushes);
}

test "MMIO overlay retains reservations and retires PT PD PDP on repeated last-close" {
    init();
    defer cleanup();
    // The VMA admission test is separate. Test both low-level reservation
    // presence and absence: an untouched anonymous VMA may have no record.
    for (0..16) |round| {
        const target = base + round * (1 << 30) + 0x1ff000;
        if (round % 2 == 0) try std.testing.expect(vm.reserveUserMapping(owner, target, 2, .linear_region, false));
        const reservations = try snapshotReservations();
        defer std.testing.allocator.free(reservations);
        const generation = spaces[0].reservation_generation;
        try std.testing.expect(vm.mapUserMmioOverlay(owner, target, physical, 8192, .{ .read = true }));
        try std.testing.expectEqual(@as(?u64, physical), vm.lookupUserMappedPaddrForVa(owner, target));
        try std.testing.expectEqual(@as(?u64, physical + 4096), vm.lookupUserMappedPaddrForVa(owner, target + 4096));
        var pt_it = spaces[0].pt_store.iterator();
        while (pt_it.next()) |slot| {
            if (spaces[0].ptPdIndex(slot).* == vm.UserAddressSpace.no_pd_index) continue;
            const page = spaces[0].ptPage(slot);
            for (page) |pte| {
                if (pte == 0) continue;
                try std.testing.expectEqual(@as(u64, 0x1d), pte & 0x1f); // Present, user, UC, RO.
                try std.testing.expect(pte & (@as(u64, 1) << 63) != 0);
            }
        }
        try std.testing.expect(vm.unmapUserMmioOverlay(owner, target, physical, 8192));
        try std.testing.expect(flushes > 0);
        try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, target));
        try unchangedReservations(reservations);
        try std.testing.expectEqual(generation, spaces[0].reservation_generation);
        try noTables();
        try std.testing.expect(vm.unmapUserMmioOverlay(owner, target, physical, 8192));
        if (round % 2 == 0) try std.testing.expect(vm.releaseUserMapping(owner, target, 2));
    }
}

test "MMIO overlay UC_MINUS uses PAT entry two and retains failure rollback" {
    init();
    defer cleanup();
    try std.testing.expect(vm.mapUserMmioOverlayWithCache(owner, base, physical, 8192, .{ .read = true, .write = true }, .uc_minus));
    var pt_it = spaces[0].pt_store.iterator();
    while (pt_it.next()) |slot| {
        if (spaces[0].ptPdIndex(slot).* == vm.UserAddressSpace.no_pd_index) continue;
        const page = spaces[0].ptPage(slot);
        for (page) |pte| {
            if (pte == 0) continue;
            try std.testing.expectEqual(@as(u64, 0x17), pte & 0x9f); // PCD, not PWT/PAT.
            try std.testing.expect(pte & (@as(u64, 1) << 63) != 0);
        }
    }
    try std.testing.expect(vm.unmapUserMmioOverlay(owner, base, physical, 8192));
    try noTables();
    for (1..4) |failure| {
        init();
        defer cleanup();
        const copy = try snapshot();
        defer destroySnapshot(copy);
        fail_translation = failure;
        try std.testing.expect(!vm.mapUserMmioOverlayWithCache(owner, base, physical, 4096, .{ .read = true }, .uc_minus));
        try unchanged(copy);
    }
}

test "MMIO overlay WC uses proven PAT slot four and unmaps cleanly" {
    init();
    defer cleanup();
    try std.testing.expect(vm.mapUserMmioOverlayWithCache(owner, base, physical, 8192, .{ .read = true, .write = true }, .wc_pat4));
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    for (spaces[0].ptPage(slot).*[0..2]) |pte| {
        try std.testing.expectEqual(@as(u64, 1 << 7), pte & ((1 << 7) | (1 << 4) | (1 << 3)));
        try std.testing.expect((pte & 0x7) == 0x7);
    }
    try std.testing.expect(vm.unmapUserMmioOverlay(owner, base, physical, 8192));
    try noTables();
}

test "MMIO overlay starts with absent leaves in the formerly reserved low window" {
    init();
    defer cleanup();
    const target: u64 = 0x71c0_0000;
    const bytes: usize = 512 << 10;
    const index: usize = @intCast((target >> 21) & 0x1ff);
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 0, 1, index).?;
    const page = spaces[0].ptPage(slot);
    for (0..bytes / 4096) |i|
        try std.testing.expectEqual(@as(u64, 0), page[i]);

    try std.testing.expect(vm.mapUserMmioOverlayWithCache(owner, target, physical, bytes, .{ .read = true, .write = true }, .uc_minus));
    try std.testing.expectEqual(@as(usize, 0), flushes); // No old translation exists.
    try std.testing.expectEqual(@as(?u64, physical), vm.lookupUserMappedPaddrForVa(owner, target));
    const mapped = try snapshot();
    defer destroySnapshot(mapped);
    try std.testing.expect(!vm.mapUserMmioOverlay(owner, target, physical, 4096, .{ .read = true }));
    try unchanged(mapped); // Existing user PTE cannot be replaced.

    try std.testing.expect(vm.unmapUserMmioOverlay(owner, target, physical, bytes));
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, target));
    const before_reuse = flushes;
    try std.testing.expect(vm.mapUserMmioOverlay(owner, target, physical, 4096, .{ .read = true }));
    try std.testing.expectEqual(before_reuse, flushes); // Cleared PTE needs no publish shootdown.
    try std.testing.expect(vm.unmapUserMmioOverlay(owner, target, physical, 4096));
}

test "MMIO overlay preflight rejects a supervisor PTE atomically" {
    init();
    defer cleanup();
    const target: u64 = 0x71c0_0000;
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 0, 1, @intCast((target >> 21) & 0x1ff)).?;
    const page = spaces[0].ptPage(slot);
    page[127] = physical | 3; // Unexpected supervisor leaf must never be replaced.
    const before = try snapshot();
    defer destroySnapshot(before);
    try std.testing.expect(!vm.mapUserMmioOverlay(owner, target, physical, 512 << 10, .{ .read = true }));
    try unchanged(before);
    try std.testing.expectEqual(@as(usize, 0), flushes);
    page[127] = target + 127 * 4096 | 7; // User-owned identity mapping is not replaceable.
    const with_user = try snapshot();
    defer destroySnapshot(with_user);
    try std.testing.expect(!vm.mapUserMmioOverlay(owner, target, physical, 512 << 10, .{ .read = true }));
    try unchanged(with_user);
}

test "MMIO overlay identity preflight rolls back a later PT allocation failure" {
    init();
    defer cleanup();
    const target: u64 = 0x71df_f000;
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 0, 1, @intCast((target >> 21) & 0x1ff)).?;
    try std.testing.expectEqual(@as(u64, 0), spaces[0].ptPage(slot).*[511]);
    const before = try snapshot();
    defer destroySnapshot(before);
    pt_fail_at = pt_alloc_calls + 1;
    try std.testing.expect(!vm.mapUserMmioOverlay(owner, target, physical, 8192, .{ .read = true }));
    try unchanged(before);
    try std.testing.expectEqual(@as(usize, 0), flushes); // New path never became reachable.
}

test "MMIO overlay cache proof checks PAT and every MTRR page across CPU snapshots" {
    var boot = mtrr.CacheSnapshot{
        .pat = 6 | (@as(u64, 7) << 16),
        .physical_bits = 36,
        .capability = 1 | (1 << 10),
        .default_type = (1 << 11),
    };
    try std.testing.expect(boot.valid());
    try std.testing.expect(boot.rangeIsUncached(0xfe000000, 8192));
    var high = boot;
    high.physical_bits = 46;
    try std.testing.expect(high.rangeIsUncached(0x380000000000, 4096));
    try std.testing.expect(!boot.rangeIsUncached(0x380000000000, 4096));
    try std.testing.expect(!high.rangeIsUncached(1 << 46, 4096));
    high.default_type |= 6; // High MMIO cannot silently become WB.
    try std.testing.expect(!high.rangeIsUncached(0x380000000000, 4096));
    try std.testing.expect(high.rangeSupportsUncachedMapping(0x380000000000, 4096));
    try std.testing.expect(!high.rangeSupportsUncachedMapping(1 << 46, 4096));
    try std.testing.expect(!high.rangeSupportsUncachedMapping(0xfffffffffffff000, 8192));
    try std.testing.expect(!high.rangeSupportsUncachedMapping(0x380000000001, 4096));
    high.pat |= @as(u64, 6) << 24; // Entry 3 must really be UC.
    try std.testing.expect(!high.rangeSupportsUncachedMapping(0x380000000000, 4096));
    var other = boot;
    try std.testing.expect(boot.matches(&other));
    for ([_]u6{ 8, 32, 40, 48, 56 }) |shift| {
        other = boot;
        other.pat ^= @as(u64, 6) << shift;
        try std.testing.expect(boot.matches(&other));
    }
    for ([_]u6{ 0, 16, 24 }) |shift| {
        other = boot;
        other.pat ^= @as(u64, 1) << shift;
        try std.testing.expect(!boot.matches(&other));
    }
    // Firmware/bootloader PAT pair observed on the native 2-vCPU fixture.
    boot.pat = 0x0000010500070406;
    other = boot;
    other.pat = 0x0007040600070406;
    try std.testing.expect(boot.matches(&other));
    other = boot;
    other.pat ^= 1;
    try std.testing.expect(!boot.matches(&other));
    other = boot;
    other.pat &= ~(@as(u64, 0xff) << 16);
    try std.testing.expect(!other.valid());
    other = boot;
    other.pat |= @as(u64, 6) << 24;
    try std.testing.expect(!other.valid());
    other = boot;
    other.physical_bits = 40;
    try std.testing.expect(!boot.matches(&other));
    other = boot;
    other.default_type |= 6;
    try std.testing.expect(!boot.matches(&other));
    try std.testing.expect(!other.rangeIsUncached(0xfe000000, 4096));
    other.default_type &= ~@as(u64, 1 << 11);
    try std.testing.expect(!other.valid());
    const address_mask: u64 = 0xffffff000;
    // A non-UC page between UC endpoints must reject the entire mapping.
    boot.ranges[0] = .{ .base = 0xfe001000 | 1, .mask = address_mask | (1 << 11) };
    try std.testing.expect(boot.valid());
    try std.testing.expect(boot.rangeIsUncached(0xfe000000, 4096));
    try std.testing.expect(boot.rangeIsUncached(0xfe002000, 4096));
    try std.testing.expect(!boot.rangeIsUncached(0xfe000000, 12288));
    try std.testing.expect(!boot.rangeIsUncached(0xfe001000, 4096)); // MTRR WC is not UC.
    boot.ranges[0].base = 0xfe001000 | 6;
    try std.testing.expect(!boot.rangeIsUncached(0xfe001000, 4096));
    other = boot;
    other.ranges[0].base = 0xfe002000 | 6;
    try std.testing.expect(!boot.matches(&other));
    boot.ranges[0].base = 0xfe001000;
    boot.default_type |= 6;
    try std.testing.expect(boot.rangeIsUncached(0xfe001000, 4096));
    try std.testing.expect(!boot.rangeIsUncached(0xfe000000, 8192));
    boot.ranges[0].mask &= ~@as(u64, 1 << 13); // Noncontiguous variable mask.
    try std.testing.expect(!boot.valid());
    boot.ranges[0] = .{};
    boot.default_type &= ~@as(u64, 0xff);
    try std.testing.expect(!boot.rangeIsUncached(0, 4096));
    try std.testing.expect(!boot.rangeIsUncached(0xfffff, 4096));
    try std.testing.expect(!boot.rangeIsUncached(0x100000, 0));
    try std.testing.expect(!boot.rangeIsUncached(0x100000, 4097));
    try std.testing.expect(!boot.rangeIsUncached(0xfffffffffffff000, 8192));
    try std.testing.expect(!boot.rangeIsUncached(0xffffff000, 8192));
}

test "MMIO overlay UC_MINUS admits proven WB and rejects conflicting MTRRs" {
    const address: u64 = 0x380000000000;
    var proof = mtrr.CacheSnapshot{
        .pat = 6 | (@as(u64, 7) << 16),
        .physical_bits = 46,
        .capability = 3 | (1 << 10),
        .default_type = (1 << 11) | 6,
    };
    try std.testing.expect(proof.rangeIsUcMinusUncached(address, 8192));
    try std.testing.expect(!proof.rangeIsUncached(address, 8192));
    const mask: u64 = (((@as(u64, 1) << 46) - 1) & ~@as(u64, 4095)) | (1 << 11);
    proof.ranges[0] = .{ .base = address | 6, .mask = mask };
    try std.testing.expect(proof.rangeIsUcMinusUncached(address, 4096));
    proof.ranges[1] = proof.ranges[0];
    try std.testing.expect(proof.rangeIsUcMinusUncached(address, 4096));
    for ([_]u8{ 1, 4, 5 }) |conflict| {
        proof.ranges[1].base = address | conflict;
        try std.testing.expect(!proof.rangeIsUcMinusUncached(address, 4096));
    }
    proof.ranges[2] = .{ .base = address, .mask = mask }; // UC dominates.
    try std.testing.expect(proof.rangeIsUcMinusUncached(address, 4096));
    proof.ranges[2] = .{ .base = (address + 4096) | 1, .mask = mask };
    proof.ranges[1] = proof.ranges[0];
    try std.testing.expect(!proof.rangeIsUcMinusUncached(address, 8192));
    try std.testing.expect(!proof.rangeIsUcMinusUncached(address + 1, 4096));
    try std.testing.expect(!proof.rangeIsUcMinusUncached(address, 0));
    proof.pat ^= @as(u64, 1) << 16;
    try std.testing.expect(!proof.rangeIsUcMinusUncached(address, 4096));
}

test "MMIO overlay ordinary MMIO UC_MINUS preserves the same PTE encoding" {
    init();
    defer cleanup();
    try std.testing.expect(vm.mapUserMmioLinearRegionWithProt(owner, base, physical, 4096, .{ .read = true }, .uc_minus));
    var pt_it = spaces[0].pt_store.iterator();
    while (pt_it.next()) |slot| {
        if (spaces[0].ptPdIndex(slot).* == vm.UserAddressSpace.no_pd_index) continue;
        const page = spaces[0].ptPage(slot);
        for (page) |pte| {
            if (pte == 0) continue;
            try std.testing.expectEqual(@as(u64, 0x15), pte & 0x9f);
            try std.testing.expect(pte & (@as(u64, 1) << 63) != 0);
        }
    }
}

test "MMIO overlay translation and table-capacity failures roll back before PTE publication" {
    // Fail each of the new PDP/PD/PT physical-address lookups.
    for (1..4) |failure| {
        init();
        defer cleanup();
        const before = try snapshot();
        defer destroySnapshot(before);
        fail_translation = failure;
        try std.testing.expect(!vm.mapUserMmioOverlay(owner, base, physical, 4096, .{ .read = true }));
        try unchanged(before);
        try noTables();
    }
    init();
    defer cleanup();
    // Leave one descriptor available, then fail allocation of the next bank.
    for (1..512) |pd|
        try std.testing.expect(vm.ensureUserPtSlotForPd(&spaces[0], 2, 0, pd) != null);
    const before = try snapshot();
    defer destroySnapshot(before);
    for (0..8) |_| {
        pt_fail_at = pt_alloc_calls + 2;
        try std.testing.expect(!vm.mapUserMmioOverlay(owner, base + 0x1ff000, physical, 8192, .{ .read = true }));
        try unchanged(before);
    }
}

test "MMIO overlay rejects existing PTEs and wrong-backing close without changing either page" {
    init();
    defer cleanup();
    const target = base + 0x1ff000;
    try std.testing.expect(vm.mapUserMmioOverlay(owner, target + 4096, physical + 4096, 4096, .{ .read = true, .write = true }));
    const before = try snapshot();
    defer destroySnapshot(before);
    try std.testing.expect(!vm.mapUserMmioOverlay(owner, target, physical, 8192, .{ .read = true }));
    try unchanged(before);
    try std.testing.expect(!vm.unmapUserMmioOverlay(owner, target, physical + 4096, 8192));
    try unchanged(before);
    try std.testing.expect(vm.unmapUserMmioOverlay(owner, target, physical, 8192));
    try noTables();
}

test "MMIO overlay last-close preserves neighboring supervisor PTEs and their parents" {
    init();
    defer cleanup();
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    const neighbor: u64 = physical + 4096 | 3; // Present writable supervisor page.
    writeFixturePte(&spaces[0], slot, 1, neighbor);
    try std.testing.expect(vm.mapUserMmioOverlay(owner, base, physical, 4096, .{ .read = true }));
    try std.testing.expect(vm.unmapUserMmioOverlay(owner, base, physical, 4096));
    try std.testing.expectEqual(neighbor, spaces[0].ptPage(slot).*[1]);
    try std.testing.expectEqual(@as(u64, 0), spaces[0].ptPage(slot).*[0]);
    try std.testing.expectEqual(@as(usize, 1), usedPtSlots());
    try std.testing.expectEqual(@as(usize, 1), usedSlots(&spaces[0].pd_store));
    try std.testing.expectEqual(@as(usize, 1), usedSlots(&spaces[0].pdp_store));
    const before = try snapshot();
    defer destroySnapshot(before);
    try std.testing.expect(!vm.mapUserMmioOverlay(owner, base + 4096, physical, 4096, .{ .read = true }));
    try unchanged(before);
    writeFixturePte(&spaces[0], slot, 1, 0);
    try std.testing.expect(vm.unmapUserMmioOverlay(owner, base, physical, 4096));
    try noTables();
}

const MmioRetirementFixture = struct {
    backing: @import("memory/physical_access_test.zig").BackingSet,
    storage: []align(4096) u8,
    state: *kernel.KernelState,
    free_list: *kernel.FreePageList,

    fn start() !@This() { return startPages(513); }
    fn startPages(pages: usize) !@This() {
        init();
        var backing = try @import("memory/physical_access_test.zig").BackingSet.initMixed(&.{ .{ .first = physical, .pages = pages }, .{ .first = 0x201000, .pages = 3 } });
        errdefer backing.deinit();
        const storage = try std.testing.allocator.alignedAlloc(u8, .fromByteUnits(4096), kernel.runtimeStorageBytes());
        errdefer std.testing.allocator.free(storage);
        try std.testing.expect(kernel.initRuntimeStorage(storage));
        const state = try std.testing.allocator.create(kernel.KernelState);
        errdefer std.testing.allocator.destroy(state);
        try state.initFromDetectedRegionsInPlace(1);
        const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    state.invocation_test_allocator = invocation_allocator.interface();
        const free_list = try std.testing.allocator.create(kernel.FreePageList);
        errdefer std.testing.allocator.destroy(free_list);
        free_list.* = .{};
        @import("memory/shared_discard_slots.zig").global.init(2, free_list);
        return .{ .backing = backing, .storage = storage, .state = state, .free_list = free_list };
    }
    fn end(self: *@This()) void {
        _ = @import("memory/shared_discard_slots.zig").global.reclaim();
        cleanup();
        self.backing.deinit();
        std.testing.allocator.destroy(self.free_list);
        std.testing.allocator.destroy(self.state);
        std.testing.allocator.free(self.storage);
    }
    fn map(self: *@This(), principal: kernel.PrincipalId, va: u64, count: usize) !void {
        _ = try self.state.createAnonymousVmaWithPages(principal, va, count * 4096, .{ .read = true, .write = true }, .{ .read = true, .write = true }, .{ .private = true, .anonymous = true }, self.free_list);
        for (0..count) |i| {
            const mapping = @import("user_copy.zig").resolveNativeVmaFaultMappingWithAddressSpaceLocked(self.state, self.free_list, principal, va + i * 4096, false, false).?;
            try std.testing.expect(vm.mapNativeVmaFaultPage(principal, va + i * 4096, mapping));
        }
    }
    fn syscall(self: *@This(), number: u64, args: [6]u64) !u64 {
        // Only VM/VMO operations below execute. All other hook fields retain
        // poison so an accidental unrelated callback cannot silently succeed.
        var h: @import("syscalls.zig").Hooks = undefined;
        h.free_list = self.free_list;
        var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
        frame.rax = number;
        frame.rdi = args[0];
        frame.rsi = args[1];
        frame.rdx = args[2];
        frame.r10 = args[3];
        frame.r8 = args[4];
        frame.r9 = args[5];
        return @import("syscall/fd.zig").dispatch(h, self.state, owner, &frame) orelse error.TestUnexpectedResult;
    }
};

test "MMIO overlay production munmap returns only acknowledged whole trim and middle pages" {
    const sc = @import("syscall/numbers.zig");
    for ([_][2]usize{ .{ 0, 3 }, .{ 0, 1 }, .{ 2, 1 }, .{ 1, 1 } }) |cut| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
        try f.free_list.seedContiguousRange(physical, 128);
        try f.map(owner, base, 3);
        retirement.capture();
        const before = f.free_list.len;
        try std.testing.expectEqual(sc.syscall_ok, try f.syscall(sc.syscall_munmap, .{ base + cut[0] * 4096, cut[1] * 4096, 0, 0, 0, 0 }));
        try std.testing.expectEqual(before + cut[1], f.free_list.len);
        try std.testing.expect(retirement.returns >= cut[1]);
        try std.testing.expect(retirement.acknowledgements[0] != 0);
        vm.clearUserAddressSpace(owner);
        f.state.releasePrincipalNativeMemory(owner, f.free_list);
        try std.testing.expectEqual(@as(usize, 128), f.free_list.len);
    }
}

test "MMIO overlay production MAP_FIXED and mremap retire source and target before return" {
    const sc = @import("syscall/numbers.zig");
    const abi = @import("kernel_abi_root").vm_abi;
    for (0..3) |mode| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
        try f.free_list.seedContiguousRange(physical, 128);
        try f.map(owner, base, 3);
        if (mode == 2) try f.map(owner, base + 0x10000, 3);
        retirement.capture();
        const result = if (mode == 0)
            try f.syscall(sc.syscall_mmap, .{ 0, base, 3 * 4096, abi.prot_read | abi.prot_write, abi.mmap_fixed | abi.mmap_anonymous | abi.mmap_private, 0 })
        else
            try f.syscall(sc.syscall_mremap, .{ base, 3 * 4096, 4096, if (mode == 2) abi.mremap_maymove | abi.mremap_fixed else 0, if (mode == 2) base + 0x10000 else 0, 0 });
        try std.testing.expectEqual(if (mode == 2) base + 0x10000 else base, result);
        try std.testing.expect(retirement.returns >= 2);
        vm.clearUserAddressSpace(owner);
        f.state.releasePrincipalNativeMemory(owner, f.free_list);
        try std.testing.expectEqual(@as(usize, 128), f.free_list.len);
    }
}

test "MMIO overlay production revoke waits for both address spaces before final FD return" {
    const sc = @import("syscall/numbers.zig");
    var f = try MmioRetirementFixture.start();
    defer f.end();
    // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    const child = kernel.processPrincipalFromIndex(1).?;
    const fd = try f.state.createAnonymousVmoFdWithPages(owner, 4096, .{ .read = true, .write = true, .map_read = true, .map_write = true, .close = true, .revoke = true }, .{}, 0, f.free_list);
    _ = try f.state.mmapFd(owner, fd, base, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
    try f.state.cloneVmaTableForFork(owner, child);
    const pa = f.state.nativeVmaInitialMapping(owner, base).?.paddr;
    try std.testing.expect(vm.mapLazyUserPaddrsWithProt(owner, base, &.{pa}, .{ .read = true }));
    try std.testing.expect(vm.mapLazyUserPaddrsWithProt(child, base, &.{pa}, .{ .read = true }));
    retirement.capture();
    try std.testing.expectEqual(sc.syscall_ok, try f.syscall(sc.syscall_vmo_revoke, .{ fd, 0, 0, 0, 0, 0 }));
    try std.testing.expectEqual(@as(usize, 1), retirement.acknowledgements[0]);
    try std.testing.expectEqual(@as(usize, 1), retirement.acknowledgements[1]);
    try std.testing.expectEqual(@as(usize, 128), f.free_list.len);
}

test "MMIO overlay exec handoff retires staged CR3 once with unchanged shootdown count" {
    var counts: [2]usize = undefined;
    for (0..2) |variant| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
        try f.free_list.seedContiguousRange(physical, 128);
        const staged = kernel.processPrincipalFromIndex(1).?;
        try f.map(owner, base, 1);
        try f.map(staged, base, 1);
        retirement.capture();
        const before = flushes;
        try std.testing.expect(vm.lockVmTransactionPair(staged, owner));
        defer vm.unlockVmTransactionPair(staged, owner);
        try vm.cloneAddressSpaceMetadataForFork(staged, owner);
        // exec's explicit synchronizeUserMemoryForPrincipal is a privileged
        // CR3 rendezvous. Model that unchanged call through the same hook;
        // the production transfer and both actual clear calls run below.
        flushPage(owner, 0);
        if (variant == 0) {
            // Baseline: the old implementation moved VMA ownership first.
            try f.state.replaceVmaTableForExec(owner, staged, f.free_list);
        } else {
            retirement.exec_source = f.state.getVmaTable(staged).?;
            @import("syscall/process.zig").ExecTransferTest.run(f.state, f.free_list, owner, staged);
            retirement.exec_source = null;
            try std.testing.expectEqual(@as(u64, 0), spaces[1].cr3);
            for (retirement.records[0..retirement.len]) |record| {
                if (record.space == 1) try std.testing.expect(record.ack != 0);
            }
        }
        vm.clearUserAddressSpace(staged); // cleanupProcess's existing clear
        counts[variant] = flushes - before;
        try std.testing.expectEqual(@as(usize, 1), retirement.acknowledgements[1]);
        f.state.releasePrincipalNativeMemory(staged, f.free_list);
        vm.clearUserAddressSpace(owner);
        f.state.releasePrincipalNativeMemory(owner, f.free_list);
        try std.testing.expectEqual(@as(usize, 128), f.free_list.len);
    }
    try std.testing.expectEqual(@as(usize, 3), counts[0]);
    try std.testing.expectEqual(counts[0], counts[1]);
    std.debug.print("exec shootdowns: before={d} after={d} staged=1 cleanup-extra=0 (unchanged explicit destination rendezvous modeled)\n", .{ counts[0], counts[1] });
}

test "MMIO overlay PMM probe observes successful publication only" {
    var f = try MmioRetirementFixture.start();
    defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    retirement.capture();
    const before = retirement.sequence;
    try std.testing.expectError(error.InvalidState, f.free_list.appendPage(physical + 1));
    try std.testing.expectError(error.RegionNotFound, f.free_list.appendPage(physical - 4096));
    try std.testing.expectError(error.FreeRangeOverlap, f.free_list.appendPage(physical));
    try std.testing.expectEqual(before, retirement.sequence);
    const pa = try f.free_list.popFront();
    try f.free_list.appendPage(pa);
    try std.testing.expectEqual(before + 1, retirement.sequence);
}

// Dispatch links trap entry code, but these VM tests must never enter a trap
// or switch hardware contexts. Fail instead of emulating privileged execution.
export fn saveCurrentThreadXState() callconv(.winapi) void {
    @panic("unexpected host XState save");
}
export fn restoreCurrentThreadXState() callconv(.c) void {
    @panic("unexpected host XState restore");
}
export fn resumeAfterFatalUserException(_: kernel.PrincipalId, _: u8, _: *@import("interrupts.zig").TrapFrame) callconv(.winapi) void {
    @panic("unexpected host fatal exception");
}

test "MMIO overlay last FD return inherits both alias acknowledgements" {
    const sc = @import("syscall/numbers.zig");
    var f = try MmioRetirementFixture.start();
    defer f.end();
    // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    const fd = try f.state.createAnonymousVmoFdWithPages(owner, 4096, .{ .map_read = true, .map_write = true, .close = true }, .{}, 0, f.free_list);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    const pa = f.state.nativeVmoPagePaddr(ref, 0).?;
    for ([_]u64{ base, base + 8192 }) |va| {
        _ = try f.state.mmapFd(owner, fd, va, 4096, .{ .read = true }, .{ .shared = true }, 0);
        try std.testing.expect(vm.mapLazyUserPaddrsWithProt(owner, va, &.{pa}, .{ .read = true }));
    }
    retirement.capture();
    for ([_]u64{ base, base + 8192 }) |va| {
        try std.testing.expectEqual(sc.syscall_ok, try f.syscall(sc.syscall_munmap, .{ va, 4096, 0, 0, 0, 0 }));
        try std.testing.expectEqual(@as(usize, 127), f.free_list.len);
    }
    try f.state.closeFdWithFreeList(owner, fd, f.free_list);
    try std.testing.expectEqual(@as(usize, 128), f.free_list.len);
    for (retirement.records[0..retirement.len]) |record| try std.testing.expect(record.returned);
}

test "MMIO overlay remote process unmap uses target CR3 retirement" {
    const sc = @import("syscall/numbers.zig");
    var f = try MmioRetirementFixture.start();
    defer f.end();
    // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    const child = kernel.processPrincipalFromIndex(1).?;
    try f.map(child, base, 2);
    const fd = try f.state.createProcessFd(owner, .{ .principal_raw = @intFromEnum(child) }, .{ .map_into = true }, .{}, 0);
    var h: @import("syscalls.zig").Hooks = undefined;
    h.free_list = f.free_list;
    var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rax = sc.syscall_process_unmap;
    frame.rdi = fd;
    frame.rsi = base;
    frame.rdx = 8192;
    retirement.capture();
    try std.testing.expectEqual(@as(?u64, sc.syscall_ok), @import("syscall/process.zig").dispatch(h, f.state, owner, &frame));
    try std.testing.expectEqual(@as(usize, 0), retirement.acknowledgements[0]);
    try std.testing.expectEqual(@as(usize, 1), retirement.acknowledgements[1]);
    try std.testing.expectEqual(@as(usize, 128), f.free_list.len);
}

test "MMIO overlay unpublished PT rollback requires no acknowledgement" {
    init();
    defer cleanup();
    retirement.capture();
    // PDP and PD translation succeed; the new PT address fails before the
    // parent can expose it. All newly acquired storage is returned.
    fail_translation = translations + 3;
    try std.testing.expectEqual(@as(?usize, null), vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0));
    try std.testing.expectEqual(@as(usize, 0), flushes);
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
}

// 512 is a PT leaf span, not an admission limit or publication batch.
const SequenceFixture = struct {
    count: usize,
    fail_at: ?usize = null,
    bad_at: ?usize = null,
    calls: usize = 0,
    pub fn at(self: *@This(), index: usize) ?u64 {
        // During the entire preflight no earlier leaf may have been published.
        if (self.calls < self.count)
            std.debug.assert(vm.lookupUserMappedPaddrForVa(owner, base) == null);
        self.calls += 1;
        if (self.fail_at == index) return null;
        return physical + @as(u64, @intCast(index)) * 4096 + @as(u64, if (self.bad_at == index) 1 else 0);
    }
};

test "MMIO overlay page iterator spans PT boundaries and exceeds former PFN array" {
    for ([_]usize{ 511, 512, 513, 131072, 131073, 131079 }) |count| {
        init();
        var source = SequenceFixture{ .count = count };
        try std.testing.expect(vm.lockVmTransaction(owner));
        defer vm.unlockVmTransaction(owner);
        try std.testing.expect(vm.mapTrustedUserPageSequence(owner, base, count, &source, SequenceFixture.at, .{ .read = true, .write = true }, false));
        try std.testing.expectEqual(count * 2, source.calls);
        for (0..count) |i| try std.testing.expectEqual(@as(?u64, physical + i * 4096), vm.lookupUserMappedPaddrForVa(owner, base + i * 4096));
        try std.testing.expectEqual(@as(usize, 1), spaces[0].reservations.capacity - vm.freeUserReservationSlotCount(owner));
        cleanup();
    }
}

test "MMIO overlay page iterator crosses an unaligned PT and retires only its first leaf" {
    init();
    defer cleanup();
    try std.testing.expect(vm.lockVmTransaction(owner));
    defer vm.unlockVmTransaction(owner);
    const start = base + 511 * 4096;
    const before = vm.userPtUsage(&spaces[0]);
    var source = SequenceFixture{ .count = 3 };
    try std.testing.expect(vm.mapTrustedUserPageSequence(owner, start, 3, &source, SequenceFixture.at, .{ .read = true }, false));
    try std.testing.expectEqual(@as(usize, 6), source.calls);
    const mapped = vm.userPtUsage(&spaces[0]);
    try std.testing.expectEqual(before.user_tables + 2, mapped.user_tables);
    try std.testing.expectEqual(before.user_entries + 3, mapped.user_entries);
    try std.testing.expect(vm.unmapUserLinearRegion(owner, start, 4096));
    const remaining = vm.userPtUsage(&spaces[0]);
    try std.testing.expectEqual(before.user_tables + 1, remaining.user_tables);
    try std.testing.expectEqual(before.user_entries + 2, remaining.user_entries);
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, start));
    for (1..3) |page|
        try std.testing.expectEqual(@as(?u64, physical + page * 4096), vm.lookupUserMappedPaddrForVa(owner, start + page * 4096));
}

test "MMIO overlay page iterator late failure and preparation failure publish nothing" {
    for (0..4) |failure| {
        init();
        defer cleanup();
        const count = 513;
        var source = SequenceFixture{ .count = count };
        if (failure == 0) source.fail_at = count - 1;
        if (failure == 1) source.bad_at = count - 1;
        if (failure == 2) pt_fail_at = 3; // descriptor bank + first PT, then next PT
        if (failure == 3) pt_fail_at = 5; // reservation directory preparation after both PTs
        const reservations = try snapshotReservations();
        defer std.testing.allocator.free(reservations);
        try std.testing.expect(!vm.mapTrustedUserPageSequence(owner, base, count, &source, SequenceFixture.at, .{ .read = true }, false));
        for (0..count) |i| try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, base + i * 4096) == null);
        try unchangedReservations(reservations);
        if (failure < 2) try std.testing.expectEqual(@as(usize, 0), pt_alloc_calls);
    }
}

test "MMIO overlay page iterator rejects last PTE collision and preserves low zero policy" {
    init();
    defer cleanup();
    const count = 513;
    try std.testing.expect(vm.mapTrustedUserPaddrsWithProt(owner, base + (count - 1) * 4096, &.{physical}, .{ .read = true }));
    var source = SequenceFixture{ .count = count };
    const allocations = pt_alloc_calls;
    try std.testing.expect(!vm.mapTrustedUserPageSequence(owner, base, count, &source, SequenceFixture.at, .{ .read = true }, false));
    try std.testing.expectEqual(allocations, pt_alloc_calls);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, base) == null);
    try std.testing.expectEqual(@as(?u64, physical), vm.lookupUserMappedPaddrForVa(owner, base + (count - 1) * 4096));
    const One = struct {
        fn at(_: void, _: usize) ?u64 {
            return physical;
        }
    };
    try std.testing.expect(!vm.mapTrustedUserPageSequence(owner, 0, 1, {}, One.at, .{ .read = true, .write = true, .exec = true }, true));
    try std.testing.expect(vm.mapTrustedUserPageSequence(owner, 0, 1, {}, One.at, .{ .read = true, .exec = true }, true));
}

var iterator_batch_entries: [2][6]u64 = undefined;
fn copyIteratorBatch(_: kernel.PrincipalId, address: u64, out: []u8) bool {
    if (address != 0x1000 or out.len != @sizeOf(@TypeOf(iterator_batch_entries))) return false;
    @memcpy(out, std.mem.asBytes(&iterator_batch_entries));
    return true;
}

test "MMIO overlay FD iterator maps shared and preserves private ZOD branches" {
    const abi = @import("kernel_abi_root").vm_abi;
    const sc = @import("syscall/numbers.zig");
    for (0..3) |mode| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 513 * 4096 }});
        try f.free_list.seedContiguousRange(physical, 513);
        const rights = kernel.FdRights{ .map_read = true, .map_write = true, .share = true, .close = true };
        const fd = if (mode == 2)
            try f.state.createZeroOnDemandVmoFd(owner, 513 * 4096, rights, .{}, 16)
        else
            try f.state.createAnonymousVmoFdWithPages(owner, 513 * 4096, rights, .{}, 16, f.free_list);
        const flags = if (mode == 1) abi.mmap_private else abi.mmap_shared;
        try std.testing.expectEqual(sc.syscall_err_invalid, try f.syscall(sc.syscall_mmap, .{ fd, base, 131073 * 4096, abi.prot_read, flags, 0 }));
        try std.testing.expectEqual(base, try f.syscall(sc.syscall_mmap, .{ fd, base, 513 * 4096, abi.prot_read | abi.prot_write, flags, 0 }));
        if (mode == 0) {
            try std.testing.expectEqual(@as(?u64, physical + 512 * 4096), vm.lookupUserMappedPaddrForVa(owner, base + 512 * 4096));
        } else try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, base) == null);
    }
}

test "MMIO overlay process map iterator batch rolls back earlier published entry" {
    const abi = @import("kernel_abi_root").process_abi;
    const fd_abi = @import("kernel_abi_root").vm_abi;
    const sc = @import("syscall/numbers.zig");
    for ([_]bool{ true, false }) |missing_last| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        const child = kernel.processPrincipalFromIndex(1).?;
        const process_fd = try f.state.createProcessFd(owner, .{ .principal_raw = @intFromEnum(child), .state = .active, .exit_code = 0 }, .{ .map_into = true, .close = true }, .{}, 16);
        const fd = try f.state.createAnonymousVmoFd(owner, 3 * 4096, .{ .map_read = true, .map_write = true, .share = true, .close = true }, .{}, 16);
        const ref = f.state.nativeVmoRefForFd(owner, fd).?;
        try f.state.installNativeVmoPages(ref, 0, &.{ physical, physical + 4096 }, null);
        if (!missing_last) try f.state.installNativeVmoPages(ref, 2, &.{physical + 8192}, null);
        iterator_batch_entries = .{
            .{ fd, base, 4096, fd_abi.prot_read, 0, abi.process_map_flag_shared },
            .{ fd, base + (1 << 21), 8192, fd_abi.prot_read, 4096, abi.process_map_flag_shared },
        };
        var h: @import("syscalls.zig").Hooks = undefined;
        h.free_list = f.free_list;
        h.copy_user_bytes_from_va = copyIteratorBatch;
        var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
        frame.rax = sc.syscall_process_map_batch;
        frame.rdi = process_fd;
        frame.rsi = 0x1000;
        frame.rdx = 2;
        const result = @import("syscall/process.zig").dispatch(h, f.state, owner, &frame).?;
        if (missing_last) {
            try std.testing.expect(result != sc.syscall_ok);
            try std.testing.expect(f.state.vmaEntryForVaConst(child, base) == null);
            try std.testing.expect(f.state.vmaEntryForVaConst(child, base + (1 << 21)) == null);
            try std.testing.expect(vm.lookupUserMappedPaddrForVa(child, base) == null);
            try std.testing.expect(vm.lookupUserMappedPaddrForVa(child, base + (1 << 21)) == null);
            try std.testing.expectEqual(spaces[1].reservations.capacity, vm.freeUserReservationSlotCount(child));
        } else {
            try std.testing.expectEqual(sc.syscall_ok, result);
            try std.testing.expectEqual(@as(?u64, physical), vm.lookupUserMappedPaddrForVa(child, base));
            try std.testing.expectEqual(@as(?u64, physical + 8192), vm.lookupUserMappedPaddrForVa(child, base + (1 << 21) + 4096));
        }
    }
}

test "MMIO overlay capsule DMA resolution owns invocation workspace through failure and success" {
    const sc = @import("syscall/numbers.zig");
    const abi = @import("kernel_abi_root").capsule_abi;
    var f = try MmioRetirementFixture.start();
    defer f.end();
    // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    var backend = kernel.InvocationStorageTestAllocator{};
    defer backend.deinit();
    f.state.invocation_test_allocator = backend.interface();
    try std.testing.expect(!@import("iommu.zig").isActive());
    const fd = try f.state.createAnonymousVmoFd(owner, 3 * 4096, .{ .map_read = true, .map_write = true, .share = true, .close = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    try f.state.installNativeVmoPages(ref, 0, &.{ physical, physical + 4096 }, null);
    _ = try f.state.mmapFd(owner, fd, base, 3 * 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
    const device = try f.state.createDeviceFd(owner, 0x1001, .{ .query = true, .derive_dma = true, .dma_read = true, .dma_write = true, .close = true }, .{}, 16);
    var h: @import("syscalls.zig").Hooks = undefined;
    h.free_list = f.free_list;
    var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rax = sc.syscall_capsule_derive_dma_buffer;
    frame.rdi = device;
    frame.rsi = base + 7;
    frame.rdx = abi.dma_iova_kernel_choose;
    frame.r10 = 3 * 4096 - 7;
    backend.fail_at = backend.calls + 1;
    try std.testing.expectEqual(sc.syscall_err_invalid, @import("syscall/capsule.zig").dispatch(h, f.state, owner, &frame).?);
    try std.testing.expectEqual(@as(usize, 0), backend.active());
    backend.fail_at = 0;
    try f.state.setVmaProtRange(owner, base + 8192, 4096, .{ .read = true });
    backend.fail_return = true;
    try std.testing.expectEqual(sc.syscall_err_invalid, @import("syscall/capsule.zig").dispatch(h, f.state, owner, &frame).?);
    try std.testing.expect(f.state.descriptor_storage.pending != null);
    // Backing PFNs remain VMO-owned even though the temporary list is pending.
    try std.testing.expectEqual(@as(?u64, physical), f.state.nativeVmoPagePaddr(ref, 0));
    backend.fail_return = false;
    f.state.retryInvocationStorage();
    try f.state.setVmaProtRange(owner, base + 8192, 4096, .{ .read = true, .write = true });
    try f.state.installNativeVmoPages(ref, 2, &.{physical + 8192}, null);
    const dma_fd = @import("syscall/capsule.zig").dispatch(h, f.state, owner, &frame).?;
    try std.testing.expect(dma_fd >= @import("kernel_abi_root").fd_abi.first_dynamic_fd);
    const dma = f.state.dmaBufferObjectForFd(owner, @intCast(dma_fd), .{}).?;
    try std.testing.expectEqual(physical + 7, dma.iova);
    try std.testing.expectEqual(@as(usize, 0), backend.active());
    try std.testing.expectEqual(@as(?u64, physical + 8192), f.state.nativeVmoPagePaddr(ref, 2));
}

test "MMIO overlay scratch returned PMM page backs VMO and supports UC WC restoration without image neighbor retagging" {
    const platform = @import("arch/x86_64/platform.zig");
    const T = platform.ScratchReturnTest;
    const plan = @import("memory/ram_cache_vm_plan.zig");
    const paging = @import("memory/ram_cache_paging.zig");
    var f = try MmioRetirementFixture.start();
    defer f.end();
    // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try T.begin();
    defer T.end();
    try std.testing.expectError(error.KernelImageAlias, plan.measure(&.{T.tail}, &.{}));
    try T.withdraw();
    try T.ack();
    try std.testing.expectError(error.InvalidState, T.giveBack(f.free_list));
    try std.testing.expectEqual(@as(usize, 0), f.free_list.pageCount());
    try std.testing.expectError(error.KernelImageAlias, plan.measure(&.{T.tail}, &.{}));
    try f.free_list.installRegions(&.{.{ .id = 0, .start = T.pa, .end = T.pa + 3 * 4096 }});
    try T.giveBack(f.free_list);
    try std.testing.expectEqual(@as(usize, 2), f.free_list.pageCount());
    const fd = try f.state.createAnonymousVmoFdWithPages(owner, 4096, .{ .read = true, .write = true, .map_read = true, .map_write = true, .close = true }, .{}, 0, f.free_list);
    _ = try f.state.mmapFd(owner, fd, base, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
    const pa = f.state.nativeVmaInitialMapping(owner, base).?.paddr;
    try std.testing.expect(pa >= T.tail and pa < T.tail + 8192);
    try std.testing.expectEqual(@as(usize, 1), f.free_list.pageCount());
    try std.testing.expect(vm.mapLazyUserPaddrsWithProt(owner, base, &.{pa}, .{ .read = true }));
    spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
    const persistent_leaf = T.leaf(T.pa).*;
    const adjacent_leaf = T.leaf(T.pa + 3 * 4096).*;
    for ([_]u3{ 3, 0, 4, 0 }) |pat| {
        var captured: [4]paging.AliasSource = undefined;
        const requirements = try plan.measure(&.{pa}, &captured);
        try std.testing.expect(requirements.leaves >= 2);
        try std.testing.expectEqual(@as(usize, 0), requirements.splits);
        const sources = try std.testing.allocator.alloc(paging.AliasSource, requirements.sources);
        defer std.testing.allocator.free(sources);
        const leaves = try std.testing.allocator.alloc(paging.Leaf, requirements.leaves);
        defer std.testing.allocator.free(leaves);
        const collected = try plan.collect(&.{pa}, sources);
        try std.testing.expect(requirements.sources <= captured.len);
        try std.testing.expectEqualDeep(collected, captured[0..requirements.sources]);
        var prepared = try plan.prepare(&.{pa}, captured[0..requirements.sources], leaves, &.{});
        defer prepared.release();
        prepared.withdraw();
        try std.testing.expectEqual(@as(u64, 0), T.leaf(pa).* & 1);
        // Privileged all-CPU barriers are covered by the cache writer's host
        // architecture adapter; this test checks actual captured VMO/identity PTEs.
        prepared.publish(pat);
        for (prepared.leaves) |leaf| {
            const value = leaf.entry.*;
            const actual: u3 = @intCast(((value >> 3) & 3) | ((value >> 5) & 4));
            try std.testing.expectEqual(pat, actual);
            try std.testing.expect(value & 1 != 0);
        }
        try std.testing.expectEqual(persistent_leaf, T.leaf(T.pa).*);
        try std.testing.expectEqual(adjacent_leaf, T.leaf(T.pa + 3 * 4096).*);
    }
    try std.testing.expectError(error.KernelImageAlias, plan.measure(&.{T.pa}, &.{}));
    try std.testing.expectError(error.KernelImageAlias, plan.measure(&.{T.pa + 3 * 4096}, &.{}));
}

test "MMIO overlay G3 PDP PD and PT banks exceed old limits through fault lookup unmap" {
    init();
    defer cleanup();
    // 65 distinct PML4 slots require 65 PDPs; avoid allocating user backing by
    // mapping the fixture's physical page at sparse, real hardware VA tuples.
    for (2..67) |pml4| {
        const va = @as(u64, @intCast(pml4)) << 39;
        try std.testing.expect(vm.mapNativeVmaFaultPage(owner, va, .{ .paddr = physical, .prot = .{ .read = true, .write = true } }));
        try std.testing.expectEqual(@as(?u64, physical), vm.lookupUserMappedPaddrForVa(owner, va));
    }
    try std.testing.expectEqual(@as(usize, 65), usedSlots(&spaces[0].pdp_store));
    try std.testing.expectEqual(@as(usize, 65), usedSlots(&spaces[0].pd_store));
    for (2..67) |pml4| {
        const va = @as(u64, @intCast(pml4)) << 39;
        try std.testing.expect(vm.unmapPresentRemoteUserRegion(owner, va, 4096));
        try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, va));
    }
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages);

    // Preserve both independent stresses as descriptor packing changes:
    // exceed 512 PT metadata banks AND 64 hardware PD pages.
    const count = @max(512 * pt_storage.slots_per_bank, 64 * 512) + 1;
    for (0..count) |i| {
        // The normal mapper and the fault mapper share ensureUserPtSlotForPd.
        // Materialize one leaf per 2 MiB to exercise 513 real descriptor banks.
        const va = base + (@as(u64, @intCast(i)) << 21);
        try std.testing.expect(vm.mapNativeVmaFaultPage(owner, va, .{ .paddr = physical, .prot = .{ .read = true, .write = true } }));
    }
    try std.testing.expect(spaces[0].ptCapacity() / pt_storage.slots_per_bank >= 513);
    try std.testing.expect(usedSlots(&spaces[0].pd_store) >= 65);
    for ([_]usize{ 0, 32767, 32768 }) |i| {
        const va = base + (@as(u64, @intCast(i)) << 21);
        try std.testing.expectEqual(@as(?u64, physical), vm.lookupUserMappedPaddrForVa(owner, va));
        // Fault into the last table, whose descriptor is in bank 513.
        try std.testing.expect(vm.mapNativeVmaFaultPage(owner, va + 4096, .{ .paddr = physical + 4096, .prot = .{ .read = true } }));
        try std.testing.expectEqual(@as(?u64, physical + 4096), vm.lookupUserMappedPaddrForVa(owner, va + 4096));
    }
    try std.testing.expect(vm.unmapPresentRemoteUserRegion(owner, base, count * (1 << 21)));
    try noTables();
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
}

test "MMIO overlay G3 every path and journal acquisition rolls back with original grants" {
    // First path: three directory/bank/page triples, then journal's triple.
    for (1..13) |failure| {
        for ([_]bool{ false, true }) |reject_returns| {
            init();
            defer cleanup();
            const saved = try snapshot();
            defer destroySnapshot(saved);
            pt_fail_at = failure;
            pt_release_fail = reject_returns;
            defer pt_release_fail = false;
            try std.testing.expect(!vm.mapUserMmioOverlay(owner, base, physical, 4096, .{ .read = true }));
            try std.testing.expectEqual(@as(usize, 0), usedPtSlots());
            try std.testing.expectEqual(@as(usize, 0), spaces[0].pt_store.assignments.count);
            var empty_descriptors = spaces[0].pt_store.iterator();
            while (empty_descriptors.next()) |slot| try std.testing.expectEqual(@as(u16, 0), spaces[0].pt_store.descriptor(slot).?.user_present_count);
            try std.testing.expect(std.mem.allEqual(u64, &spaces[0].pml4, 0));
            try std.testing.expectEqual(@as(usize, 0), flushes); // No path published yet.
            pt_release_fail = false;
            vm.clearUserAddressSpace(owner);
            try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
            try unchanged(saved);
        }
    }
    // Fail growth while another complete mapping and its parent pages live.
    for (1..13) |failure| {
        init();
        defer cleanup();
        try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, .{ .paddr = physical, .prot = .{ .read = true } }));
        const saved = try snapshot();
        defer destroySnapshot(saved);
        const acquired = pt_alloc_calls;
        pt_fail_at = acquired + failure;
        const ok = vm.mapUserMmioOverlay(owner, @as(u64, 66) << 39, physical, 4096, .{ .read = true });
        if (!ok) {
            try unchanged(saved);
            try std.testing.expectEqual(@as(usize, 1), spaces[0].pt_store.assignments.count);
            var total_present: usize = 0;
            var descriptors = spaces[0].pt_store.iterator();
            while (descriptors.next()) |slot| total_present += spaces[0].pt_store.descriptor(slot).?.user_present_count;
            try std.testing.expectEqual(@as(usize, 1), total_present);
        }
        try std.testing.expectEqual(@as(?u64, physical), vm.lookupUserMappedPaddrForVa(owner, base));
    }
}

test "MMIO overlay G3 footprint observation" {
    init();
    defer cleanup();
    std.debug.print("G3 sizeof_AS={d} initial_grants={d} initial_table_zero_bytes={d}\n", .{ @sizeOf(vm.UserAddressSpace), pt_live_pages, @sizeOf(@TypeOf(spaces[0].pml4)) });
    try std.testing.expect(@sizeOf(vm.UserAddressSpace) < 64 * 1024);
    try vm.buildEmptyUserAddressSpace(owner, .none);
    std.debug.print("G3 empty_AS_grants={d}\n", .{pt_live_pages});
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, .{ .paddr = physical, .prot = .{ .read = true } }));
    std.debug.print("G3 one_fault_grants={d}\n", .{pt_live_pages});
    vm.clearUserAddressSpace(owner);
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
}

// Model the interval before synchronous ACK completion. A child may become
// unreachable through any ancestor, but its owned descriptor cannot be reused.
const G3Retirement = struct {
    const Record = struct {
        store: *pt_storage.Store,
        slot: usize,
        pa: u64,
        root: *const u64,
        upper: *const u64,
        parent: *const u64,
        ack: bool = false,
        returned: bool = false,
        fn reachable(self: @This()) bool {
            return self.root.* & 1 != 0 and self.upper.* & 1 != 0 and
                self.parent.* & 1 != 0 and self.parent.* & 0x000f_ffff_ffff_f000 == self.pa;
        }
    };
    records: [3]Record,
    acknowledgements: usize = 0,
    fn capture() G3Retirement {
        const space = &spaces[0];
        const root = &space.pml4[1];
        const pdp = space.pdpPage(0);
        const pd = space.pdPage(0);
        return .{ .records = .{
            .{ .store = &space.pdp_store, .slot = 0, .pa = @intFromPtr(pdp), .root = root, .upper = root, .parent = root },
            .{ .store = &space.pd_store, .slot = 0, .pa = @intFromPtr(pd), .root = root, .upper = root, .parent = &pdp[0] },
            .{ .store = &space.pt_store, .slot = 0, .pa = @intFromPtr(space.ptPage(0)), .root = root, .upper = &pdp[0], .parent = &pd[0] },
        } };
    }
    fn acknowledge(self: *@This(), principal: kernel.PrincipalId) void {
        std.debug.assert(principal == owner);
        // These checks run BEFORE the emulated remote CPU sends its ACK.
        for (&self.records) |*record| {
            if (record.ack) continue;
            const entry = record.store.descriptor(record.slot).?;
            std.debug.assert(@intFromPtr(entry.page.?) == record.pa);
            std.debug.assert(entry.pml4 != pt_storage.no_index);
            std.debug.assert(record.store.firstFreeSlot() != record.slot);
            if (!record.reachable()) record.ack = true;
        }
        self.acknowledgements += 1;
    }
    fn returning(self: *@This(), pa: u64) void {
        for (&self.records) |*record| {
            if (record.pa != pa) continue;
            std.debug.assert(record.ack and !record.returned and !record.reachable());
            // Rejection retains ownership; only successful return is terminal.
            if (!pt_release_fail) record.returned = true;
        }
    }
};
var g3_retirement: ?*G3Retirement = null;

test "MMIO overlay G3 ACK protects PDP PD PT PFNs and slots through return rejection" {
    for ([_]bool{ false, true }) |clear| {
        init();
        defer cleanup();
        try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, .{ .paddr = physical, .prot = .{ .read = true } }));
        spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
        var probe = G3Retirement.capture();
        g3_retirement = &probe;
        defer g3_retirement = null;
        pt_release_fail = true;
        defer pt_release_fail = false;
        if (clear) vm.clearUserAddressSpace(owner) else try std.testing.expect(vm.unmapPresentRemoteUserRegion(owner, base, 4096));
        try std.testing.expectEqual(@as(usize, 1), probe.acknowledgements);
        for (probe.records) |record| {
            try std.testing.expect(record.ack and !record.returned);
            try std.testing.expect(record.store.descriptor(record.slot).?.page != null);
        }
        pt_release_fail = false;
        vm.clearUserAddressSpace(owner);
        for (probe.records) |record| try std.testing.expect(record.returned);
        try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
    }
}

var g3_capture_on_failure = false;
test "MMIO overlay G3 ACK protects published preparation rollback" {
    init();
    defer cleanup();
    // First path: nine page grants + three journal grants. The second PT
    // fails after the first path is already visible, but before leaf stores.
    var probe: G3Retirement = undefined;
    g3_retirement = &probe;
    g3_capture_on_failure = true;
    defer {
        g3_retirement = null;
        g3_capture_on_failure = false;
    }
    pt_fail_at = 13;
    try std.testing.expect(!vm.mapUserMmioOverlay(owner, base + (1 << 21) - 4096, physical, 8192, .{ .read = true }));
    try std.testing.expectEqual(@as(usize, 1), probe.acknowledgements);
    for (probe.records) |record| try std.testing.expect(record.returned and record.ack);
    try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
}

test "MMIO overlay G3 shootdown counts cover complete trees and empty parent batches" {
    for ([_]bool{ false, true }) |parents_only| {
        init();
        defer cleanup();
        for (2..67) |pml4| {
            const va = @as(u64, @intCast(pml4)) << 39;
            try std.testing.expect(vm.mapNativeVmaFaultPage(owner, va, .{ .paddr = physical, .prot = .{ .read = true } }));
        }
        if (parents_only) {
            // Model a previously detached/acknowledged PT whose empty parents
            // are still owned. This synthetic fixture has no hardware readers.
            var it = spaces[0].pd_store.iterator();
            while (it.next()) |_| {
                const entry = it.current.?;
                if (entry.pml4 != vm.UserAddressSpace.no_pd_index) @memset(entry.page.?, 0);
            }
            spaces[0].pt_store.freeDetached();
        }
        flushes = 0;
        try std.testing.expect(vm.unmapPresentRemoteUserRegion(owner, 2 << 39, 65 * (@as(usize, 1) << 39)));
        try std.testing.expectEqual(@as(usize, 1), flushes); // All 65 trees share one ACK.
        try noTables();
        try std.testing.expectEqual(@as(usize, 0), pt_live_pages);
    }
}

test "MMIO overlay G3 shootdown counts for unmap clear and reset" {
    for (0..5) |operation| {
        init();
        defer cleanup();
        try std.testing.expect(vm.mapUserMmioOverlay(owner, base, physical, 4096, .{ .read = true }));
        spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
        flushes = 0;
        switch (operation) {
            0 => try std.testing.expect(vm.unmapPresentRemoteUserRegion(owner, base, 4096)),
            1 => try std.testing.expect(vm.unmapUserMmioOverlay(owner, base, physical, 4096)),
            2 => vm.clearUserAddressSpace(owner),
            3 => try vm.buildEmptyUserAddressSpace(owner, .none),
            4 => try vm.cloneAddressSpaceMetadataForFork(kernel.processPrincipalFromIndex(1).?, owner),
            else => unreachable,
        }
        try std.testing.expectEqual(@as(usize, 1), flushes);
        std.debug.print("G3 shootdown operation={d} count={d}\n", .{ operation, flushes });
    }
}

test "MMIO overlay reservation storage exceeds 2048 and checked u64 records split and merge" {
    init();
    defer cleanup();
    for (0..2049) |index| try std.testing.expect(vm.reserveUserMapping(owner, base + index * 8192, 1, .linear_region, false));
    try std.testing.expectEqual(@as(u64, 2049), spaces[0].reservations.live);
    const wide_base: u64 = 1 << 44;
    const count: u64 = @as(u64, std.math.maxInt(u32)) + 1;
    try std.testing.expect(vm.reserveUserMapping(owner, wide_base, count, .linear_region, true));
    try std.testing.expect(vm.releaseUserMapping(owner, wide_base + 4096, 1));
    try std.testing.expect(vm.reserveUserMapping(owner, wide_base + 4096, 1, .linear_region, true));
    var records = spaces[0].reservations.iterator();
    var found = false;
    while (records.next()) |record| if (record.value.base_va == wide_base) {
        try std.testing.expectEqual(count, record.value.page_count);
        found = true;
    };
    try std.testing.expect(found);
    try std.testing.expect(!vm.reserveUserMapping(owner, 4096, std.math.maxInt(u64), .linear_region, false));
    try std.testing.expectEqual(@as(usize, 0), flushes);
}

test "MMIO overlay reservation central unmap allocation failure preserves record and PTE" {
    init();
    defer cleanup();
    var source = SequenceFixture{ .count = 3 };
    try std.testing.expect(vm.mapTrustedUserPageSequence(owner, base, 3, &source, SequenceFixture.at, .{ .read = true }, false));
    var index: usize = 0;
    while (spaces[0].reservations.live < spaces[0].reservations.capacity) : (index += 1)
        try std.testing.expect(vm.reserveUserMapping(owner, base + (1 << 28) + index * 8192, 1, .linear_region, false));
    const live = spaces[0].reservations.live;
    const old_flushes = flushes;
    pt_fail_at = pt_alloc_calls + 1;
    try std.testing.expect(!vm.unmapPresentUserLinearRegion(owner, base + 4096, 4096));
    try std.testing.expectEqual(live, spaces[0].reservations.live);
    try std.testing.expectEqual(@as(?u64, physical + 4096), vm.lookupUserMappedPaddrForVa(owner, base + 4096));
    try std.testing.expectEqual(old_flushes, flushes);
    pt_fail_at = 0;
    try std.testing.expect(vm.unmapPresentUserLinearRegion(owner, base + 4096, 4096));
    try std.testing.expectEqual(live + 1, spaces[0].reservations.live);
}

test "MMIO overlay AS retirement closes new loans but retains recursive and waiting loans" {
    init();
    defer cleanup();
    const first = table.borrow(0).?;
    const waiting = table.borrow(0).?;
    try std.testing.expect(vm.lockAddressSpace(owner));
    try std.testing.expect(vm.lockAddressSpace(owner));
    vm.retireUserAddressSpace(owner);
    try std.testing.expect(table.borrow(0) == null);
    try std.testing.expect(!table.loansEnded(first));
    vm.unlockAddressSpace(owner);
    vm.unlockAddressSpace(owner);
    table.endBorrow(first);
    try std.testing.expect(!table.loansEnded(waiting));
    table.endBorrow(waiting);
    try std.testing.expect(table.loansEnded(first));
    table.reclaimRetiredBody(first);
    try std.testing.expect(table.retired_head == null);
    try std.testing.expect(table.borrow(0) == null);
    var empty: kernel.FreePageList = .{};
    try std.testing.expect(table.ensureSlot(0, &empty) == first);
    const republished = table.borrow(0).?;
    table.endBorrow(republished);
}

test "MMIO overlay fork reservation OOM leaves destination records and PTEs unchanged" {
    for (1..6) |failure| {
        init();
        defer cleanup();
        var source = SequenceFixture{ .count = 3 };
        try std.testing.expect(vm.mapTrustedUserPageSequence(owner, base, 3, &source, SequenceFixture.at, .{ .read = true }, false));
        const child = kernel.processPrincipalFromIndex(1).?;
        for (0..70) |index| try std.testing.expect(vm.reserveUserMapping(child, base + index * 8192, 1, .linear_region, false));
        const before = try snapshot();
        defer destroySnapshot(before);
        const old_flushes = flushes;
        pt_fail_at = pt_alloc_calls + failure;
        try std.testing.expectError(error.OutOfFreePages, vm.cloneAddressSpaceMetadataForFork(child, owner));
        try unchanged(before);
        try std.testing.expectEqual(old_flushes, flushes);
    }
}

test "MMIO overlay AS waiter loan survives withdrawal until A admission finishes" {
    init();
    defer cleanup();
    const space = &spaces[0];
    // Model another CPU holding A while the actual admission path waits.
    // Host tests cannot execute STI/CLI, but use the production atomics and
    // publication/borrow protocol; the test-only wait emits a CPU pause.
    // The waiter is CPU 1 with diagnostics and CPU 0 (stack fallback) without.
    // The simulated owner must differ from both, or the waiter takes the
    // recursive path and is admitted before retirement.
    space.lock_state.owner_cpu = 2;
    space.lock_state.depth = 1;
    @atomicStore(u8, &space.lock_state.value, 1, .release);
    const Waiter = struct {
        admitted: bool = true,
        fn run(self: *@This()) void {
            if (@hasDecl(@import("root"), "setTestLockDiagnosticsCpu")) @import("root").setTestLockDiagnosticsCpu(1);
            self.admitted = vm.lockAddressSpace(owner);
            if (self.admitted) vm.unlockAddressSpace(owner);
        }
    };
    var waiter = Waiter{};
    const thread = try std.Thread.spawn(.{}, Waiter.run, .{&waiter});
    var joined = false;
    defer if (!joined) {
        @atomicStore(u8, &space.lock_state.value, 0, .release);
        thread.join();
    };
    while (table.loansEnded(space)) std.atomic.spinLoopHint();
    table.retire(0);
    try std.testing.expect(!table.loansEnded(space));
    @atomicStore(u8, &space.lock_state.value, 0, .release);
    thread.join();
    joined = true;
    try std.testing.expect(!waiter.admitted);
    try std.testing.expect(table.loansEnded(space));
    table.reclaimRetiredBody(space);
    var empty: kernel.FreePageList = .{};
    _ = table.ensureSlot(0, &empty).?;
}

test "MMIO overlay high window maps high PA independently and keeps failed mappings private" {
    init();
    defer cleanup();
    const mmio = @import("memory/mmio.zig");
    const nx: u64 = @as(u64, 1) << 63;
    var root: [512]u64 align(4096) = @splat(0);
    var first: [512]u64 align(4096) = @splat(0);
    root[0] = @intFromPtr(&first) | 3 | nx;
    first[0] = 0x1003; // synthetic copy-window PT, owned by the fixture
    var window = @import("arch/x86_64/platform.zig").MmioWindow{ .root = &root, .first_pd = .{ .physical = @intFromPtr(&first), .words = &first }, .allocator = ptAllocator(), .physical_limit = @as(u64, 1) << 52 };
    defer window.storage.freeDetached(); // host root detached; no CPU borrowed it
    const pa: u64 = (@as(u64, 1) << 48) + 4096;
    const va = try window.map(pa, 8192, nx | 0x1b);
    try std.testing.expectEqual(mmio.window_base + (1 << 21), va);
    // VT-d discovers the extended aperture after reading its first page.
    // Cache evidence cannot lend a larger extent before mapping succeeds.
    try std.testing.expect(window.lookup(pa, 12288, nx | 0x1b) == null);
    pt_fail_at = pt_alloc_calls + 1;
    try std.testing.expectError(error.OutOfMemory, window.map(pa, 12288, nx | 0x1b));
    try std.testing.expect(window.lookup(pa, 12288, nx | 0x1b) == null);
    try std.testing.expectEqual(@as(?u64, va), window.lookup(pa, 8192, nx | 0x1b));
    pt_fail_at = 0;
    const extended = try window.map(pa, 12288, nx | 0x1b);
    try std.testing.expectEqual(@as(?u64, extended), window.lookup(pa, 12288, nx | 0x1b));
    try std.testing.expectEqual(@as(?u64, extended + 17), window.lookup(pa + 17, 4000, nx | 0x1b));
    try std.testing.expectEqual(@as(u64, 0x1003), first[0]); // copy-window slot untouched
    try std.testing.expect(window.overlaps(pa, 4096));
    try std.testing.expect(window.deviceCacheAllowed(pa, 4096, false));
    try std.testing.expect(!window.deviceCacheAllowed(pa, 4096, true));
    try std.testing.expectError(error.CacheConflict, window.map(pa, 4096, nx | 1));
    try std.testing.expectError(error.InvalidRange, window.map(window.physical_limit - 4096, 8192, nx | 0x1b));
    pt_fail_at = pt_alloc_calls + 1;
    try std.testing.expectError(error.OutOfMemory, window.map(pa + 0x10000, 4096, nx | 1));
    try std.testing.expect(window.lookup(pa + 0x10000, 4096, nx | 1) == null);
    pt_fail_at = 0;
    _ = try window.map(pa + 0x10000, 4096, nx | 1);
    try std.testing.expect(!window.deviceCacheAllowed(pa + 0x10000, 4096, false));
    try window.validate(0x1000);
    const newest = window.records.?;
    const saved_va = newest.virtual;
    newest.virtual = newest.next.?.virtual;
    try std.testing.expectError(error.UnknownTable, window.validate(0x1000));
    newest.virtual = saved_va;
    // A user bit at any kernel parent or leaf invalidates the ownership proof.
    root[0] |= 4;
    try std.testing.expectError(error.UnknownTable, window.validate(0x1000));
    root[0] &= ~@as(u64, 4);
    first[1] |= 4;
    try std.testing.expectError(error.UnknownTable, window.validate(0x1000));
    first[1] &= ~@as(u64, 4);
    const window_pt: *[512]u64 = @ptrFromInt(first[1] & 0x000f_ffff_ffff_f000);
    window_pt[0] |= 4;
    try std.testing.expectError(error.UnknownTable, window.validate(0x1000));
    window_pt[0] &= ~@as(u64, 4);
    // A foreign PTE must not be normalized into a valid UC record.
    const valid_leaf = window_pt[0];
    window_pt[0] = (pa + 0x100000) | nx | 0x1b;
    const foreign_leaves = window_pt.*;
    try std.testing.expectError(error.UnknownTable, window.validate(0x1000));
    try std.testing.expectEqualSlices(u64, &foreign_leaves, window_pt);
    window_pt[0] = valid_leaf;
    // Last page of slot 510 is usable; the next page belongs to image slot 511.
    const end = mmio.window_base + mmio.window_bytes;
    window.next_va = end - 4096;
    const edge_pa = pa + 0x40000;
    try std.testing.expectEqual(end - 4096, try window.map(edge_pa, 4096, nx | 0x1b));
    try std.testing.expectEqual(@as(?u64, end - 1), window.lookup(edge_pa + 4095, 1, nx | 0x1b));
    try std.testing.expect(window.lookup(edge_pa + 4095, 2, nx | 0x1b) == null);
    try std.testing.expect(window.lookup(edge_pa, 4096, nx | 1) == null);
    try std.testing.expectError(error.NoVirtualSpace, window.map(edge_pa + 4096, 4096, nx | 0x1b));
    try std.testing.expectError(error.InvalidRange, window.map(std.math.maxInt(u64) - 4095, 8192, nx | 0x1b));
    try window.validate(0x1000);
    try std.testing.expectEqual(valid_leaf, window_pt[0]);
    try std.testing.expectEqual(@as(u64, 0x1003), first[0]);
    window.sealed = true;
    try std.testing.expectEqual(extended, try window.map(pa, 8192, nx | 0x1b));
    try std.testing.expectError(error.Sealed, window.map(pa + 0x20000, 4096, nx | 1));
}

test "MMIO overlay intrusive PMM must retain untranslated DMA backing until drain" {
    // A descriptor write requires withdrawal of device access. FD disappearance
    // alone cannot revoke the raw bus address already handed to a device.
    var f = try MmioRetirementFixture.start();
    defer f.end();
    // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    defer @import("memory/dma_retention.zig").complete(0x1001);
    const bytes = try std.testing.allocator.alignedAlloc(u8, .fromByteUnits(4096), 4096);
    defer std.testing.allocator.free(bytes);
    @memset(bytes, 0x5a);
    const page: u64 = @intFromPtr(bytes.ptr);
    const regions = [_]@import("memory/free_page_list.zig").RegionBoundary{.{ .id = 1, .start = page, .end = page + 4096 }};
    try f.free_list.installRegions(&regions);
    try std.testing.expect(!@import("iommu.zig").isActive());
    const fd = try f.state.createAnonymousVmoFd(owner, 4096, .{ .map_read = true, .map_write = true, .share = true, .close = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    try f.state.installNativeVmoPages(ref, 0, &.{page}, null);
    _ = try f.state.mmapFd(owner, fd, base, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
    const device = try f.state.createDeviceFd(owner, 0x1001, .{ .query = true, .derive_dma = true, .dma_read = true, .dma_write = true, .close = true }, .{}, 16);
    const sc = @import("syscall/numbers.zig");
    var h: @import("syscalls.zig").Hooks = undefined;
    h.free_list = f.free_list;
    var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rax = sc.syscall_capsule_derive_dma_buffer;
    frame.rdi = device;
    frame.rsi = base;
    frame.rdx = @import("kernel_abi_root").capsule_abi.dma_iova_kernel_choose;
    frame.r10 = 4096;
    const dma_fd = @import("syscall/capsule.zig").dispatch(h, f.state, owner, &frame).?;
    const dma = f.state.dmaBufferObjectForFd(owner, @intCast(dma_fd), .{}).?;
    try std.testing.expectEqual(page, dma.iova);
    try std.testing.expect(f.state.rangeOverlapsPinnedUserObject(owner, base, 4096));
    // Forced owner cleanup cannot assume that the driver quiesced the device.
    // This path has neither an IOMMU withdrawal nor a hardware drain ACK.
    f.state.releasePrincipalNativeMemory(owner, f.free_list);
    try std.testing.expect(!f.state.rangeOverlapsPinnedUserObject(owner, base, 4096));
    try std.testing.expect(@import("iommu.zig").physicalRangeQuarantined(page, 1));
    try std.testing.expectEqual(@as(usize, 0), f.free_list.pageCount());
}

test "MMIO overlay forced bypass DMA drains after last enabling authority and retains on timeout" {
    const retention = @import("memory/dma_retention.zig");
    const pci = @import("pci.zig");
    const Stop = struct {
        var calls: usize = 0;
        var succeeds: bool = false;
        fn run(_: u64) bool {
            calls += 1;
            return succeeds;
        }
    };
    // config_write is separately exercised: its existing BME authority must
    // not disappear from the lifetime proof merely because bus_master is false.
    for ([_]u8{ 0, 1, 2, 3, 4 }) |scenario| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        const device = pci.resourceIdFromLocation(.{ .bus = 0, .device = 3, .function = 0 });
        defer retention.complete(device);
        const bytes = try std.testing.allocator.alignedAlloc(u8, .fromByteUnits(4096), 4096);
        defer std.testing.allocator.free(bytes);
        const page: u64 = @intFromPtr(bytes.ptr);
        const regions = [_]@import("memory/free_page_list.zig").RegionBoundary{.{ .id = 1, .start = page, .end = page + 4096 }};
        try f.free_list.installRegions(&regions);
        const fd = try f.state.createAnonymousVmoFd(owner, 4096, .{ .map_read = true, .map_write = true, .close = true }, .{}, 16);
        const ref = f.state.nativeVmoRefForFd(owner, fd).?;
        try f.state.installNativeVmoPages(ref, 0, &.{page}, null);
        _ = try f.state.mmapFd(owner, fd, base, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
        _ = try f.state.createDmaMappingFd(owner, .{ .device = device, .user_va = base, .iova = page, .size = 4096 }, .{ .close = true }, .{}, 16);
        const other = kernel.processPrincipalFromIndex(1).?;
        const held = scenario >= 2;
        const other_fd = if (held) try f.state.createDeviceFd(other, device, .{
            .close = true,
            .bus_master = scenario == 2,
            .config_write = scenario == 3,
        }, .{}, 16) else 0;
        const carried = if (scenario == 4) f.state.fdEntryConst(other, other_fd).?.object else kernel.KernelObjectRef{};
        if (scenario == 4) try f.state.retainKernelObject(carried);
        Stop.calls = 0;
        Stop.succeeds = scenario != 1;
        pci.BypassDmaTest.stop = Stop.run;
        defer pci.BypassDmaTest.stop = null;
        f.state.releasePrincipalNativeMemory(owner, f.free_list);
        try std.testing.expectEqual(@as(usize, 0), f.free_list.pageCount());
        try std.testing.expect(retention.contains(page, 1));
        f.state.drainPendingDataReturns();
        if (held) {
            try std.testing.expectEqual(@as(usize, 0), Stop.calls);
            try std.testing.expectEqual(@as(usize, 0), f.free_list.pageCount());
            try f.state.closeFdWithFreeList(other, other_fd, f.free_list);
            if (scenario == 4) {
                f.state.drainPendingDataReturns();
                try std.testing.expectEqual(@as(usize, 0), Stop.calls);
                f.state.releaseKernelObject(carried);
            }
            f.state.drainPendingDataReturns();
        }
        try std.testing.expectEqual(@as(usize, 1), Stop.calls);
        if (scenario == 1) {
            try std.testing.expect(retention.contains(page, 1));
            try std.testing.expectEqual(@as(usize, 0), f.free_list.pageCount());
            f.state.drainPendingDataReturns();
            try std.testing.expectEqual(@as(usize, 1), Stop.calls);
        } else {
            try std.testing.expect(!retention.contains(page, 1));
            try std.testing.expectEqual(page, try f.free_list.popFront());
        }
    }
}

test "MMIO overlay bypass explicit DMA close keeps live driver drain contract" {
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const retention = @import("memory/dma_retention.zig");
    const fd = try f.state.createDmaMappingFd(owner, .{ .device = 0x1001, .user_va = base, .iova = physical, .size = 4096 }, .{ .close = true }, .{}, 16);
    try f.state.closeFdWithFreeList(owner, fd, f.free_list);
    try std.testing.expect(!retention.contains(physical, 1));
}

const ForkBoundary = struct {
    var allocated: bool = false;
    var ready: bool = false;
    var releases: usize = 0;
    var copied: bool = false;
    var bases: bool = false;
    var child: kernel.PrincipalId = undefined;
    pub fn principalSlotReusable(p: kernel.PrincipalId) bool {
        return kernel.processIndexFromPrincipal(p).? == 1;
    }
    pub fn allocateSuspendedThread(p: kernel.PrincipalId, _: *vm.UserAddressSpaceTable, _: @import("interrupts.zig").TrapFrame, _: *kernel.FreePageList) ?@import("scheduler_connection.zig").ThreadAllocation {
        std.debug.assert(!allocated and !ready);
        child = p;
        allocated = true;
        return .{ .index = 42, .generation = 7 };
    }
    fn check(i: usize, g: u32, p: kernel.PrincipalId) void {
        std.debug.assert(allocated and i == 42 and g == 7 and p == child);
    }
    pub fn releaseThreadGeneration(i: usize, g: u32, p: kernel.PrincipalId) bool {
        check(i, g, p);
        std.debug.assert(!ready);
        allocated = false;
        releases += 1;
        return true;
    }
    pub fn copyCurrentThreadStateToGeneration(i: usize, g: u32, p: kernel.PrincipalId) bool {
        check(i, g, p);
        copied = true;
        return true;
    }
    pub fn currentFsBase() u64 {
        return 0x12345000;
    }
    pub fn currentGsBase() u64 {
        return 0x23456000;
    }
    pub fn setThreadBasesGeneration(i: usize, g: u32, p: kernel.PrincipalId, fs: u64, gs: u64) bool {
        check(i, g, p);
        std.debug.assert(copied and fs == currentFsBase() and gs == currentGsBase());
        bases = true;
        return true;
    }
    pub fn markThreadReadyGeneration(i: usize, g: u32, p: kernel.PrincipalId, value: bool) bool {
        check(i, g, p);
        std.debug.assert(copied and bases and value);
        ready = true;
        return true;
    }
    fn reset() void {
        allocated = false;
        ready = false;
        releases = 0;
        copied = false;
        bases = false;
    }
};
const ForkPoolFailure = struct {
    upstream: kernel.ReferenceIndex.Allocator,
    calls: usize = 0,
    fail_at: usize = 0,
    fn interface(self: *@This()) kernel.ReferenceIndex.Allocator {
        return .{ .context = self, .acquire = acquire, .release = release };
    }
    fn acquire(context: *anyopaque, count: usize) ?kernel.ReferenceIndex.MappedExtent {
        const self: *@This() = @ptrCast(@alignCast(context));
        self.calls += 1;
        if (self.calls == self.fail_at) return null;
        return self.upstream.acquire(self.upstream.context, count);
    }
    fn release(context: *anyopaque, grant: kernel.ReferenceIndex.PhysicalExtent) bool {
        const self: *@This() = @ptrCast(@alignCast(context));
        return self.upstream.release(self.upstream.context, grant);
    }
};
var fork_memory: [1024 * 4096]u8 align(4096) = undefined;
test "MMIO overlay clone preparation OOM status rollback and ready publication" {
    const Case = struct {
        fn run(pool_failure: usize, pt_failure: usize, invalid_mapping: bool) ![2]usize {
            const sc = @import("syscall/numbers.zig");
            const abi = @import("kernel_abi_root").process_abi;
            var f = try MmioRetirementFixture.start();
            defer f.end();
            // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
            const k = @import("syscalls.zig").KernelLockTestSupport;
            k.lock();
            defer k.unlock();
            const host_grants = [_]kernel.PhysicalAccessTest.Mapping{.{ .physical = @intFromPtr(&fork_memory), .bytes = &fork_memory }};
            kernel.PhysicalAccessTest.host_mappings = &host_grants;
            defer kernel.PhysicalAccessTest.host_mappings = &.{};
            try f.free_list.installRegions(&.{.{ .id = 0, .start = @intFromPtr(&fork_memory), .end = @intFromPtr(&fork_memory) + fork_memory.len }});
            try f.free_list.seedContiguousRange(@intFromPtr(&fork_memory), fork_memory.len / 4096);
            // Child descriptor storage is prepared, but inactive; this exercises the
            // real admission/rollback without growing the unrelated process directory.
            const child = kernel.processPrincipalFromIndex(1).?;
            _ = f.state.removeProcessDescriptor(child);
            _ = try f.state.poolAllocator();
            const vmo = try f.state.createAnonymousVmoFdWithPages(owner, 4096, .{ .read = true, .write = true, .map_read = true, .map_write = true, .close = true }, .{}, 16, f.free_list);
            _ = try f.state.mmapFd(owner, vmo, base, 4096, .{ .read = true, .write = true }, .{ .private = true }, 0);
            const pa = f.state.nativeVmaInitialMapping(owner, base).?.paddr;
            try std.testing.expect(vm.mapLazyUserPaddrsWithProt(owner, base, &.{pa}, .{ .read = true, .write = true }));
            try std.testing.expect(vm.reserveUserMapping(owner, base + 8192, 1, .linear_region, false));
            const before = try snapshot();
            defer destroySnapshot(before);
            const old_vma = f.state.getVmaTable(owner).?.entries.get(0).?.*;
            const old_fd = f.state.getFdTable(owner).?.at(vmo).*;
            var failure = ForkPoolFailure{ .upstream = try f.state.poolAllocator(), .fail_at = pool_failure };
            f.state.pool_allocator = failure.interface();
            f.state.getVmaTable(child).?.allocator = failure.interface();
            // Reserve-node allocation must not silently reuse a free node when testing
            // its OOM path. Drafts remain owned here and are cancelled after rollback.
            var drafts: [128]?*kernel.ReferenceIndex.Node = .{null} ** 128;
            var n: usize = 0;
            while (f.state.reference_nodes.nodes.hasPreparedFree()) : (n += 1) drafts[n] = try f.state.reference_nodes.reserve(failure.upstream);
            const refs_with_drafts = f.state.reference_nodes.nodes.live;
            pt_fail_at = if (pt_failure == 0) 0 else pt_alloc_calls + pt_failure;
            const pt_start = pt_alloc_calls;
            const old_pt_pages = pt_live_pages;
            const old_free_pages = f.free_list.len;
            const old_vmo_refs = f.state.nativeVmoSlot(old_vma.vmo).?.ref_count;
            if (invalid_mapping) fail_translation = translations + 1;
            ForkBoundary.reset();
            var h: @import("syscalls.zig").Hooks = undefined;
            h.free_list = f.free_list;
            h.user_spaces = &table;
            var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
            frame.rdi = kernel.fdRightsToBits(.{ .close = true, .inspect = true });
            frame.rsi = abi.process_clone_flag_current_thread;
            const status = @import("syscall/process.zig").ForkPreparationTest.run(ForkBoundary, h, f.state, owner, &frame);
            const calls = [2]usize{ failure.calls, pt_alloc_calls - pt_start };
            if (pool_failure != 0 or pt_failure != 0 or invalid_mapping) {
                try std.testing.expectEqual(@as(u64, if (invalid_mapping) sc.syscall_err_map else sc.syscall_err_alloc), status);
                try std.testing.expect(!ForkBoundary.ready and !ForkBoundary.allocated);
                try std.testing.expectEqual(@as(usize, if (ForkBoundary.copied) 1 else 0), ForkBoundary.releases);
                try std.testing.expect(!f.state.hasActivePrincipal(child));
                try std.testing.expect(std.meta.eql(old_vma, f.state.getVmaTable(owner).?.entries.get(0).?.*));
                const current_fd = f.state.getFdTable(owner).?.at(vmo);
                try std.testing.expectEqual(old_fd.seq, current_fd.seq);
                try std.testing.expectEqualDeep(old_fd.object, current_fd.object);
                try std.testing.expectEqualDeep(old_fd.rights, current_fd.rights);
                try std.testing.expectEqualDeep(old_fd.flags, current_fd.flags);
                try std.testing.expectEqual(old_fd.authority.reference, current_fd.authority.reference);
                try std.testing.expectEqual(old_fd.cursor.offset, current_fd.cursor.offset);
                // Compare parent only: child unallocated tables are expected cleared.
                try unchanged(before);
                try std.testing.expectEqual(refs_with_drafts, f.state.reference_nodes.nodes.live);
                // Assert before fixture cleanup: a second teardown must not conceal
                // resources that the real syscall rollback forgot to return.
                try std.testing.expectEqual(old_vmo_refs, f.state.nativeVmoSlot(old_vma.vmo).?.ref_count);
                try std.testing.expectEqual(old_pt_pages, pt_live_pages);
                try std.testing.expectEqual(old_free_pages, f.free_list.len);
                try std.testing.expectEqual(@as(u64, 0), spaces[1].cr3);
                try std.testing.expect(spaces[1].pt_store.chunks == null and spaces[1].pd_store.chunks == null and spaces[1].pdp_store.chunks == null);
                try std.testing.expectEqual(@as(usize, 0), spaces[1].reservations.live);
                try std.testing.expectEqual(@as(usize, 0), spaces[1].reservation_draft.live);
                try std.testing.expectEqual(@as(usize, 0), f.state.getVmaTable(child).?.active_count);
                const child_fds = f.state.getFdTable(child).?;
                for (0..child_fds.capacity) |index| try std.testing.expect(child_fds.at(index).*.isEmpty());
            } else {
                try std.testing.expect(status >= 16 and status < 0xffff0000);
                try std.testing.expect(ForkBoundary.ready and ForkBoundary.allocated and ForkBoundary.releases == 0);
                try std.testing.expect(f.state.hasActivePrincipal(child));
                try f.state.closeFdWithFreeList(owner, @intCast(status), f.free_list);
            }
            for (drafts) |d| if (d) |node| kernel.ReferenceIndex.Pool.cancel(node);
            pt_fail_at = 0;
            vm.clearUserAddressSpace(child);
            f.state.releasePrincipalNativeMemory(child, f.free_list);
            f.state.resetProcessRuntimeTables(1);
            _ = f.state.removeProcessDescriptor(child);
            vm.clearUserAddressSpace(owner);
            f.state.releasePrincipalNativeMemory(owner, f.free_list);
            f.state.deinitPools();
            return calls;
        }
    };
    const counts = try Case.run(0, 0, false);
    try std.testing.expect(counts[0] > 0 and counts[1] > 0);
    for (1..counts[0] + 1) |fail| _ = try Case.run(fail, 0, false);
    for (1..counts[1] + 1) |fail| _ = try Case.run(0, fail, false);
    _ = try Case.run(0, 0, true);
    std.debug.print("clone rollback: pool OOM positions={}, PT/reservation OOM positions={}, invalid mapping and success controls PASS\n", .{ counts[0], counts[1] });
}

test "MMIO overlay physical withdrawal batches aliases before one ACK and reuses PT safely" {
    init();
    defer cleanup();
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, .{ .paddr = physical, .prot = .{ .read = true } }));
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base + 8192, .{ .paddr = physical, .prot = .{ .read = true } }));
    flushes = 0;
    try std.testing.expectEqual(@as(usize, 2), vm.unmapUserMappedPaddr(owner, physical));
    try std.testing.expectEqual(@as(usize, 1), flushes);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, base) == null);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, base + 8192) == null);
    try std.testing.expect(vm.unmapPresentRemoteUserRegion(owner, base, 12288));
    try noTables();
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, .{ .paddr = physical, .prot = .{ .read = true } }));
    // An old retire marker must not return a freshly reused, live table.
    try std.testing.expect(vm.unmapPresentRemoteUserRegion(owner, base + 4096, 4096));
    try std.testing.expectEqual(physical, vm.lookupUserMappedPaddrForVa(owner, base).?);
}

test "MMIO overlay RAM alias group flushes once per owner even unsorted" {
    init();
    defer cleanup();
    var leaves = [_]u64{0} ** 3;
    const aliases = [_]vm.RamCacheUserAlias{
        .{ .principal = owner, .va = base, .leaf = &leaves[0], .original = 0 },
        .{ .principal = kernel.processPrincipalFromIndex(1).?, .va = base, .leaf = &leaves[1], .original = 0 },
        .{ .principal = owner, .va = base + 8192, .leaf = &leaves[2], .original = 0 },
    };
    flushes = 0;
    vm.flushRamCacheUserAliases(&aliases);
    shared_ack_check = null;
    try std.testing.expectEqual(@as(usize, 2), flushes);
}

test "MMIO overlay cache transition invalidates full contexts not a dummy VA" {
    init();
    defer cleanup();
    spaces[0].cr3 = @intFromPtr(&spaces[0].pml4);
    spaces[1].cr3 = @intFromPtr(&spaces[1].pml4);
    expect_full_context = true;
    defer expect_full_context = false;
    flushes = 0;
    vm.flushAllUserContexts();
    try std.testing.expectEqual(@as(usize, 2), flushes);
}

test {
    _ = @import("cpu_set.zig");
    _ = @import("cpu_topology.zig");
    _ = @import("tlb_residency.zig");
    _ = @import("memory/user_vm.zig");
    _ = @import("user_copy.zig");
    _ = @import("arch/x86_64/syscall_entry_code.zig");
}


test "MMIO overlay pin index actual AS K close rollback and owner retirement" {
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    const pin_table = f.state.getVmaTable(owner).?;
    const mapping = try f.state.createDmaMappingFd(owner, .{ .device = 0x1001, .user_va = base, .iova = physical, .size = 4096 }, .{ .close = true }, .{}, 16);
    try std.testing.expect(f.state.ownerHasPinnedUserObject(owner));
    try std.testing.expect(!f.state.rangeConflictsWithDmaDerivation(owner, base, 4096, null, true, true));
    try std.testing.expect(f.state.rangeOverlapsPinnedUserObject(owner, base, 4096));
    try f.state.closeFd(owner, mapping);
    try pin_table.pinned_index.requireEmpty(pin_table.pinned_objects.count);
    // Exhaust only the logical FD inventory; install failure must never
    // leave the provisionally allocated DMA object in either pin index.
    var current: usize = 16;
    const descriptors = try f.state.fdTableForActiveProcess(owner);
    while (current < descriptors.capacity) : (current += 1) {
        if (!descriptors.at(current).object.isNull()) continue;
        _ = try f.state.createEventFd(owner, 0, .{}, .{ .close = true }, @intCast(current));
    }
    try std.testing.expectError(kernel.KernelError.TableFull, f.state.createDmaMappingFd(owner, .{ .device = 0x1001, .user_va = base, .iova = physical, .size = 4096 }, .{ .close = true }, .{}, 16));
    try pin_table.pinned_index.requireEmpty(pin_table.pinned_objects.count);
    f.state.releaseFdTableForProcessIndex(0);
    _ = try f.state.createDmaMappingFd(owner, .{ .device = 0x1001, .user_va = base, .iova = physical, .size = 4096 }, .{ .close = true }, .{}, 16);
    f.state.releasePrincipalNativeMemory(owner, f.free_list);
}

var identity_ram: [256 * 4096]u8 align(4096) = undefined;
test "thread identity resident ownership permissions fork close and quarantine" {
    const identity = @import("thread_identity.zig");
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const access = @import("memory/physical_access_test.zig");
    const mappings = [_]access.Mapping{.{ .physical = @intFromPtr(&identity_ram), .bytes = &identity_ram }};
    access.host_mappings = &mappings;
    defer access.host_mappings = &.{};
    const state = f.state;
    try f.free_list.installRegions(&.{.{ .id = 0, .start = @intFromPtr(&identity_ram), .end = @intFromPtr(&identity_ram) + identity_ram.len }});
    try f.free_list.seedContiguousRange(@intFromPtr(&identity_ram), 256);
    const space = vm.getUserSpace(owner).?;
    const fd = try identity.Test.openQualified(state, owner, f.free_list, 64);
    const ref = state.nativeVmoRefForFd(owner, fd).?;
    const vmo = state.nativeVmoSlot(ref).?;
    const header: *identity.Header = @ptrFromInt(space.thread_identity_header);
    try std.testing.expectEqual(@as(u64, 8192), header.total_bytes);
    try std.testing.expect(header.enabled == 1 and header.owner_cookie != 0);
    identity.publish(space, 63, 123);
    const line: *identity.Slot = @ptrFromInt(space.thread_identity_slots.get(63).?.*);
    try std.testing.expectEqual(@as(u64, 2), line.seq);
    try std.testing.expectEqual(@as(u64, 123), line.current);
    const rights = state.fdEntryConst(owner, fd).?.rights;
    const fdabi = @import("kernel_abi_root").fd_abi;
    try std.testing.expectEqual(fdabi.right_inspect | fdabi.right_close | fdabi.right_map_read,kernel.fdRightsToBits(rights));
    try std.testing.expectError(kernel.KernelError.InvalidState,state.dupFd(owner,fd,16,.{.map_read=true},.{}));
    try std.testing.expectError(kernel.KernelError.InvalidState,state.setFdFlags(owner,fd,.{},.{.private=true,.cloexec=true}));
    try std.testing.expect(rights.inspect and rights.close and rights.map_read and !rights.dup and !rights.transfer and !rights.share and !rights.map_write and !rights.map_exec);
    const child = kernel.processPrincipalFromIndex(1).?;
    try std.testing.expectError(kernel.KernelError.InvalidState, state.mmapFdIntoProcess(owner, fd, child, base, 4096, .{ .read = true }, .{ .shared = true }, 0));
    try std.testing.expectError(kernel.KernelError.InvalidState, state.prepareFixedFdMmapIntoProcess(owner, fd, child, base, 4096, .{ .read = true }, .{ .fixed = true, .shared = true }, 0, f.free_list));
    for ([_]kernel.VmaProt{ .{ .read = true, .write = true }, .{ .read = true, .exec = true } }) |prot|
        try std.testing.expectError(kernel.KernelError.InvalidState, state.mmapFd(owner, fd, base, 4096, prot, .{ .shared = true }, 0));
    try std.testing.expectError(kernel.KernelError.InvalidState, state.mmapFd(owner, fd, base, 4096, .{ .read = true }, .{ .private = true }, 0));
    try std.testing.expectError(kernel.KernelError.InvalidState, state.installNativeVmoPages(ref, 0, &.{4096}, f.free_list));
    try std.testing.expectError(kernel.KernelError.InvalidState, state.createNativePageView(ref, 1));
    _ = try state.mmapFd(owner, fd, base, 8192, .{ .read = true }, .{ .shared = true }, 0);
    const mapping = state.nativeVmaFaultMapping(owner, base, false, false).?;
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, mapping));
    try std.testing.expectEqual(@as(u64, 0), space.reservations.live);
    try std.testing.expect(state.nativeVmaDmaPinMode(owner, base, false) == null);
    try std.testing.expectError(kernel.KernelError.InvalidState, state.setVmaProtRange(owner, base, 8192, .{ .read = true, .write = true }));
    try state.cloneVmaTableForFork(owner, child);
    try std.testing.expect(state.nativeVmaFaultMapping(child, base, false, false) == null);
    try std.testing.expect(vm.getUserSpace(child).?.thread_identity_vmo.isNull());
    try kernel.ReferenceCheck.check(state);
    // Read-only FD closure cannot remove the kernel writer's independent root.
    try state.closeFdWithFreeList(owner, fd, f.free_list);
    try std.testing.expectEqual(@as(?u32, 2), state.nativeVmoRefCount(ref));
    identity.close(space);
    try std.testing.expect(header.enabled == 0 and space.thread_identity_header == 0);
    const before_seq = line.seq; identity.publish(space, 63, 777);
    try std.testing.expectEqual(before_seq, line.seq);
    // Inject a PMM rejection into the actual final-owned-page return path.
    const page = state.nativeVmoPagePaddr(ref, 0).?;
    const second_page = state.nativeVmoPagePaddr(ref, 1).?;
    var hold = try kernel.DmaRetentionTestHold.init(page, 1);
    defer hold.end();
    vm.clearUserAddressSpace(owner);
    identity.retire(state, space, f.free_list);
    state.releasePrincipalNativeMemory(owner, f.free_list);
    try std.testing.expect(state.hasPendingDataReturns());
    hold.end(); state.drainPendingDataReturns();
    // Other tests intentionally retain unrelated device DMA globally. Check
    // this state's return owners, rather than clearing that quarantine.
    try std.testing.expectEqual(@as(usize, 0), @atomicLoad(usize, &state.pending_data_returns, .acquire));
    try std.testing.expect(!@import("memory/dma_retention.zig").contains(page, 1));
    try std.testing.expect(!@import("memory/dma_retention.zig").contains(second_page, 1));
    try std.testing.expect(space.thread_identity_vmo.isNull() and space.thread_identity_slots.live == 0);
    try std.testing.expect(state.nativeVmoSlot(ref) == null);
    _ = vmo;
    try kernel.ReferenceCheck.check(state);
}

test "thread identity creation OOM never publishes a partial page" {
    const identity = @import("thread_identity.zig");
    for (0..8) |available| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        const access = @import("memory/physical_access_test.zig");
        const mappings = [_]access.Mapping{.{ .physical = @intFromPtr(&identity_ram), .bytes = &identity_ram }};
        access.host_mappings = &mappings;
        defer access.host_mappings = &.{};
        try f.free_list.installRegions(&.{.{ .id = 0, .start = @intFromPtr(&identity_ram), .end = @intFromPtr(&identity_ram) + identity_ram.len }});
        if (available != 0) try f.free_list.seedContiguousRange(@intFromPtr(&identity_ram), available);
        const space = vm.getUserSpace(owner).?;
        if (identity.Test.openQualified(f.state, owner, f.free_list, 64)) |fd| {
            try f.state.closeFdWithFreeList(owner, fd, f.free_list);
            identity.retire(f.state, space, f.free_list);
        } else |_| {
            try std.testing.expect(space.thread_identity_header == 0 and space.thread_identity_vmo.isNull());
            space.thread_identity_slots.deinit();
        }
        try kernel.ReferenceCheck.check(f.state);
        f.state.drainPendingDataReturns();
        try std.testing.expectEqual(@as(usize, 0), @atomicLoad(usize, &f.state.pending_data_returns, .acquire));
        var remaining = f.state.native_vmos.iterator();
        try std.testing.expect(remaining.next() == null);
    }
}

test "thread identity VMO create rejects noncanonical arguments before allocation" {
    const abi = @import("kernel_abi_root").fd_abi;
    const sc = @import("syscall/numbers.zig");
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const flags = abi.vmo_create_current_thread_page | abi.flag_private | abi.flag_cloexec;
    for ([_][3]u64{
        .{4096,0,flags}, .{0,1,flags}, .{0,0,flags | abi.flag_inherit},
        .{0,0,flags | abi.vmo_create_pager}, .{0,0,flags | abi.vmo_create_zero_on_demand},
        .{0,0,flags & ~abi.flag_private}, .{0,0,flags & ~abi.flag_cloexec},
    }) |args| {
        try std.testing.expectEqual(sc.syscall_err_invalid, try f.syscall(sc.syscall_vmo_create, .{args[0],args[1],args[2],0,0,0}));
        try std.testing.expect(vm.getUserSpace(owner).?.thread_identity_header == 0);
        try std.testing.expect(vm.getUserSpace(owner).?.thread_identity_vmo.isNull());
    }
}

test "thread identity handlers keep reservations empty across fork exec and stale FD" {
    const identity = @import("thread_identity.zig");
    const abi = @import("kernel_abi_root");
    const sc = @import("syscall/numbers.zig");
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const access = @import("memory/physical_access_test.zig");
    const mappings = [_]access.Mapping{.{ .physical = @intFromPtr(&identity_ram), .bytes = &identity_ram }};
    access.host_mappings = &mappings;
    defer access.host_mappings = &.{};
    try f.free_list.installRegions(&.{.{ .id = 0, .start = @intFromPtr(&identity_ram), .end = @intFromPtr(&identity_ram) + identity_ram.len }});
    try f.free_list.seedContiguousRange(@intFromPtr(&identity_ram), 256);
    const state = f.state;
    const space = vm.getUserSpace(owner).?;
    const fd = try identity.Test.openQualified(state, owner, f.free_list, 64);
    const old_cookie = space.thread_identity_cookie;
    const old_header: *identity.Header = @ptrFromInt(space.thread_identity_header);
    // Exercise real MMAP, including fixed replacement. Deleting either lazy
    // identity branch would create a linear reservation and fail this test.
    try std.testing.expectEqual(base, try f.syscall(sc.syscall_mmap, .{fd,base,8192,abi.vm_abi.prot_read,abi.vm_abi.mmap_shared,0}));
    try std.testing.expectEqual(base, try f.syscall(sc.syscall_mmap, .{fd,base,8192,abi.vm_abi.prot_read,abi.vm_abi.mmap_shared | abi.vm_abi.mmap_fixed,0}));
    const process_fd = try state.createProcessFd(owner, .{ .principal_raw = @intFromEnum(owner), .state = .active, .exit_code = 0 }, .{ .map_into = true, .close = true }, .{}, 16);
    var h: @import("syscalls.zig").Hooks = undefined;
    h.free_list = f.free_list;
    h.copy_user_bytes_from_va = copyIteratorBatch;
    var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rax = sc.syscall_process_map;
    frame.rdi = process_fd; frame.rsi = fd; frame.rdx = base + (1 << 21);
    frame.r10 = 4096; frame.r8 = abi.vm_abi.prot_read; frame.r9 = abi.process_abi.process_map_flag_shared;
    try std.testing.expectEqual(frame.rdx, @import("syscall/process.zig").dispatch(h,state,owner,&frame).?);
    iterator_batch_entries = .{
        .{fd,base + (2 << 21),4096,abi.vm_abi.prot_read,0,abi.process_abi.process_map_flag_shared},
        .{fd,base + (3 << 21),4096,abi.vm_abi.prot_read,4096,abi.process_abi.process_map_flag_shared},
    };
    frame.rax = sc.syscall_process_map_batch;frame.rsi = 0x1000;frame.rdx = 2;
    try std.testing.expectEqual(sc.syscall_ok,@import("syscall/process.zig").dispatch(h,state,owner,&frame).?);
    for ([_]u64{base,base+(1<<21),base+(2<<21),base+(3<<21)}) |va| {
        const mapping = state.nativeVmaFaultMapping(owner,va,false,false).?;
        try std.testing.expect(vm.mapNativeVmaFaultPage(owner,va,mapping));
    }
    try std.testing.expectEqual(@as(u64,0),space.reservations.live);
    const child = kernel.processPrincipalFromIndex(1).?;
    try vm.cloneAddressSpaceMetadataForFork(owner,child);
    try state.cloneVmaTableForFork(owner,child);
    try std.testing.expectEqual(@as(u64,0),vm.getUserSpace(child).?.reservations.live);
    for ([_]u64{base,base+(1<<21),base+(2<<21),base+(3<<21)}) |va|
        try std.testing.expect(state.vmaEntryForVaConst(child,va)==null);
    // Model the no-fail exec commit helpers in their production order. Keep
    // an old FD deliberately to prove AS-cookie reuse cannot revive it.
    vm.clearUserAddressSpace(owner);
    identity.retire(state,space,f.free_list);
    state.dropThreadIdentityVmasForExec(owner,f.free_list);
    try std.testing.expectEqual(@as(u64,0),old_header.enabled);
    const next = try identity.Test.openQualified(state,owner,f.free_list,4);
    try std.testing.expect(space.thread_identity_cookie != old_cookie);
    try std.testing.expectError(kernel.KernelError.InvalidState,state.mmapFd(owner,fd,base,4096,.{.read=true},.{.shared=true},0));
    try kernel.ReferenceCheck.check(state);
    identity.retire(state,space,f.free_list);
    try state.closeFdWithFreeList(owner,fd,f.free_list);
    try state.closeFdWithFreeList(owner,next,f.free_list);
    try state.closeFdWithFreeList(owner,process_fd,f.free_list);
    try kernel.ReferenceCheck.check(state);
}

test "MMIO overlay discard production shootdown precedes detach and K exit reclaim" {
    kernel.resetDmaRetentionForTest();
    defer kernel.resetDmaRetentionForTest();
    const sc = @import("syscall/numbers.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();
    defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();
    try f.map(owner, base, 4);
    const ref = f.state.vmaEntryForVaConst(owner, base).?.vmo;
    const first = f.state.nativeVmoPagePaddr(ref, 0).?;
    try f.state.setVmaProtRange(owner, base + 8192, 8192, .{});
    const before = flushes;
    try std.testing.expectEqual(sc.syscall_ok, try f.syscall(sc.syscall_madvise, .{ base, 16384, 4, 0, 0, 0 }));
    try std.testing.expect(flushes > before);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, base) == null);
    try std.testing.expect(f.state.nativeVmoPagePaddr(ref, 0) == null);
    try std.testing.expect(kernel.discard_pages.global.head != null);
    try std.testing.expectEqual(@as(usize, 124), f.free_list.pageCount());
    // Queue callbacks require no K/AS/shared lock and never enter the VMO.
    // This invokes the same post-exit helper used by the actual outer defer.
    k.unlock();
    k.reclaimDiscard();
    try std.testing.expect(kernel.discard_pages.global.head == null);
    try std.testing.expectEqual(@as(usize, 128), f.free_list.pageCount());
    try std.testing.expect(first != 0);
    k.lock();
    f.state.releasePrincipalNativeMemory(owner, f.free_list);
    k.unlock();
}

test "MMIO overlay discard OOM registry reclaim needs no K AS shared reentry" {
    kernel.resetDmaRetentionForTest();
    defer kernel.resetDmaRetentionForTest();
    const sc = @import("syscall/numbers.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();
    defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    f.free_list.reclaimable.discard_retired = &kernel.discard_pages.global;
    k.lock();
    try f.map(owner, base, 1);
    const mapping = try f.state.createDmaMappingFd(owner, .{ .device = 0x1001, .user_va = base, .iova = physical, .size = 4096 }, .{ .close = true }, .{}, 16);
    try std.testing.expectEqual(sc.syscall_err_invalid, try f.syscall(sc.syscall_madvise, .{ base, 4096, 4, 0, 0, 0 }));
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, base) != null);
    try f.state.closeFd(owner, mapping);
    try std.testing.expectEqual(sc.syscall_ok, try f.syscall(sc.syscall_madvise, .{ base, 4096, 4, 0, 0, 0 }));
    try std.testing.expect(vm.lockVmTransaction(owner));
    // PMM's actual pressure registry can enter under caller K/AS/shared locks.
    // The detached domain must not reacquire any of them to make progress.
    _ = f.free_list.reclaimable.reclaim();
    vm.unlockVmTransaction(owner);
    try std.testing.expect(kernel.discard_pages.global.head == null);
    f.state.releasePrincipalNativeMemory(owner, f.free_list);
    k.unlock();
    k.reclaimDiscard();
    try std.testing.expectEqual(@as(usize, 128), f.free_list.pageCount());
}

test "MMIO overlay discard actual outer defer normal inactive and remote lifecycle exits" {
    const sc = @import("syscall/numbers.zig");
    const sys = @import("syscalls.zig");
    const scheduler = @import("scheduler.zig").connection;
    const storage = @import("memory/owned_storage.zig");
    const Probe = struct {
        var exits: usize = 0;
        var ready = true;
        fn notify() void {}
        fn write(_: []const u8) void {}
        fn number(_: u64) void {}
        fn label(_: kernel.PrincipalId) []const u8 { return "test"; }
        fn exit(_: kernel.PrincipalId, frame: *@import("interrupts.zig").TrapFrame, _: ?scheduler.BeforeCurrentThreadLeaveCallback, _: ?scheduler.BeforeCurrentThreadLeaveCallback) void {
            @import("sync/lock_diagnostics.zig").assertRootEmpty();
            exits += 1;frame.rax = 0xdead;
        }
        fn data(_: *anyopaque, _: u64) bool { unreachable; }
        fn release(context: *anyopaque, mapped: storage.MappedExtent) bool {
            @import("sync/lock_diagnostics.zig").assertRootEmpty();
            const issuer: *storage.TestAllocator = @ptrCast(@alignCast(context));
            const original = issuer.interface();
            return original.release(original.context, mapped.allocation);
        }
    };
    for (0..3) |mode| {
        kernel.resetDmaRetentionForTest();
        var f = try MmioRetirementFixture.start();defer f.end();
        try scheduler.PiTestSupport.start();defer scheduler.PiTestSupport.end();
        const clock_state = @import("clockevent.zig").testInstallNotifier(Probe.notify);
        defer @import("clockevent.zig").testRestoreState(clock_state);
        var issuer: storage.TestAllocator = .{};defer issuer.deinit();
        var allocator = issuer.interface();allocator.release_mapped = Probe.release;
        var context: u8 = 0;
        const batch = try kernel.discard_pages.prepare(allocator, &context, Probe.data, .{}, 1, &.{.{ .index = 0, .paddr = 4096 }});
        try kernel.discard_pages.global.push(batch);
        var h: sys.Hooks = undefined;
        h.state=f.state;h.free_list=f.free_list;h.kernel_state_ready=&Probe.ready;
        h.write=Probe.write;h.print_hex=Probe.number;h.print_number=Probe.number;h.principal_label=Probe.label;h.exit_current_process=Probe.exit;
        if (mode==1) f.state.clearPrincipalState();
        const root = @import("root");
        if (mode==2) {
            if (@hasDecl(root,"setTestLockDiagnosticsCpu")) root.setTestLockDiagnosticsCpu(1);
            try std.testing.expect(scheduler.tryBeginPrincipalLifecycle(owner));
            if (@hasDecl(root,"setTestLockDiagnosticsCpu")) root.setTestLockDiagnosticsCpu(0);
        }
        defer if (mode==2) {
            if (@hasDecl(root,"setTestLockDiagnosticsCpu")) root.setTestLockDiagnosticsCpu(1);
            scheduler.endPrincipalLifecycle();
            if (@hasDecl(root,"setTestLockDiagnosticsCpu")) root.setTestLockDiagnosticsCpu(0);
        };
        var frame=std.mem.zeroes(@import("interrupts.zig").TrapFrame);
        frame.rax=sc.syscall_madvise;frame.rdi=base;frame.rsi=0;frame.rdx=4;
        const result=sys.KernelLockTestSupport.dispatchBody(h,&frame);
        if (mode==0) try std.testing.expectEqual(sc.syscall_ok,result);
        if (mode==1) try std.testing.expectEqual(@as(u64,0xdead),result);
        if (mode==2) try std.testing.expectEqual(sc.syscall_err_not_ready,result);
        try std.testing.expect(kernel.discard_pages.global.head==null);
        try std.testing.expectEqual(@as(usize,0),issuer.active());
    }
}

test "MMIO overlay fork partial parent write protect failure keeps parent recoverable" {
    const process = @import("syscall/process.zig");
    const sc = @import("syscall/numbers.zig");
    const abi = @import("kernel_abi_root").process_abi;
    var f = try MmioRetirementFixture.start();
    defer f.end();
    // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    const host_grants = [_]kernel.PhysicalAccessTest.Mapping{.{ .physical = @intFromPtr(&fork_memory), .bytes = &fork_memory }};
    kernel.PhysicalAccessTest.host_mappings = &host_grants;
    defer kernel.PhysicalAccessTest.host_mappings = &.{};
    try f.free_list.installRegions(&.{.{ .id = 0, .start = @intFromPtr(&fork_memory), .end = @intFromPtr(&fork_memory) + fork_memory.len }});
    try f.free_list.seedContiguousRange(@intFromPtr(&fork_memory), fork_memory.len / 4096);
    const child = kernel.processPrincipalFromIndex(1).?;
    _ = f.state.removeProcessDescriptor(child);
    _ = try f.state.poolAllocator();
    const fd = try f.state.createAnonymousVmoFdWithPages(owner, 8192, .{ .map_read = true, .map_write = true, .close = true }, .{}, 16, f.free_list);
    for (0..2) |i| {
        const va = base + i * 8192;
        _ = try f.state.mmapFd(owner, fd, va, 4096, .{ .read = true, .write = true }, .{ .private = true }, i * 4096);
        const pa = f.state.nativeVmaInitialMapping(owner, va).?.paddr;
        try std.testing.expect(vm.mapLazyUserPaddrsWithProt(owner, va, &.{pa}, .{ .read = true, .write = true }));
    }
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    const refs = f.state.nativeVmoSlot(ref).?.ref_count;
    ForkBoundary.reset();
    process.ForkPreparationTest.fail_parent_wp_after = 1;
    defer process.ForkPreparationTest.fail_parent_wp_after = null;
    var h: @import("syscalls.zig").Hooks = undefined;
    h.free_list = f.free_list;
    h.user_spaces = &table;
    var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rdi = kernel.fdRightsToBits(.{ .close = true, .inspect = true });
    frame.rsi = abi.process_clone_flag_current_thread;
    const flush_before = flushes;
    try std.testing.expectEqual(sc.syscall_err_map, process.ForkPreparationTest.run(ForkBoundary, h, f.state, owner, &frame));
    try std.testing.expect(!ForkBoundary.ready and !ForkBoundary.allocated);
    try std.testing.expect(!f.state.hasActivePrincipal(child));
    try std.testing.expectEqual(refs, f.state.nativeVmoSlot(ref).?.ref_count);
    try std.testing.expectEqual(@as(usize, 0), f.state.getVmaTable(child).?.active_count);
    try std.testing.expectEqual(@as(u64, 0), spaces[1].cr3);
    try std.testing.expect(flushes > flush_before);
    // First PTE is RO, the second still writable: this is a genuinely partial
    // commit, not a failure before mutation. Remaining COW is valid parent state.
    try std.testing.expect(spaces[0].ptPage(0)[0] & 2 == 0);
    try std.testing.expect(spaces[0].ptPage(0)[2] & 2 != 0);
    try std.testing.expect(f.state.vmaEntryForVaConst(owner, base).?.flags.fork_cow);
    const plan = f.state.prepareNativeVmaCowMapping(owner, base, true, false);
    try std.testing.expectEqual(.allocate_copy, plan.kind);
    const page = (try f.state.allocPhysicalPage(f.free_list)).paddr;
    const copied = f.state.commitNativeVmaCowMapping(owner, plan, page, f.free_list).?;
    try std.testing.expect(copied.paddr == page and copied.paddr != plan.source_paddr);
    try std.testing.expect(vm.remapTrustedUserPaddrsWithProt(owner, base, &.{page}, .{ .read = true, .write = true }));
    try std.testing.expect(spaces[0].ptPage(0)[0] & 2 != 0);
    vm.clearUserAddressSpace(owner);
    f.state.releasePrincipalNativeMemory(owner, f.free_list);
}

test "MMIO overlay discard PTE empty skips flush and present notifies before withdrawal" {
    init();
    defer cleanup();
    try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(owner, base, 4096));
    try std.testing.expectEqual(@as(usize, 0), flushes);
    try std.testing.expect(vm.mapUserMmioOverlay(owner, base + 4096, physical, 4096, .{ .read = true }));
    flushes = 0;
    try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(owner, base, 4096));
    try std.testing.expectEqual(@as(usize, 0), flushes);
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    const leaf = &spaces[0].ptPage(slot).*[1];
    const original = leaf.*;
    // A supervisor leaf later in the range must reject before any mutation.
    leaf.* &= ~@as(u64, 4); // Deliberate corruption bypasses the mandatory writer invariant.
    try std.testing.expect(!vm.invalidatePresentUserLinearRegionPtes(owner, base, 8192));
    try std.testing.expectEqual(original & ~@as(u64, 4), leaf.*);
    try std.testing.expectEqual(@as(usize, 0), flushes);
    leaf.* = original; // Restore fixture accounting unchanged.
    discard_expected_leaf = leaf;
    try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(owner, base, 8192));
    try std.testing.expectEqual(@as(usize, 1), discard_notify_count);
    try std.testing.expectEqual(@as(usize, 1), flushes);
    try std.testing.expectEqual(@as(u64, 0), leaf.*);
    try std.testing.expectEqual(@as(usize, 1), usedPtSlots());
    discard_expected_leaf = null;
    try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(owner, base, 8192));
    try std.testing.expectEqual(@as(usize, 1), flushes);
}

test "MMIO overlay native placement four paths share cursor and reject reservation pin and overlay blockers" {
    const sc = @import("syscall/numbers.zig");
    const abi = @import("kernel_abi_root");
    const v = abi.vm_abi;
    var f = try MmioRetirementFixture.start();
    defer f.end();
    // Match dispatcher K -> AS/shared/backing/PMM ordering for setup and cleanup.
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    const flags = v.mmap_private | v.mmap_anonymous | v.mmap_noreserve;
    const first = try f.syscall(sc.syscall_mmap, .{ 0, 0, 4096, 0, flags, 0 });
    try std.testing.expectEqual(base, first);
    // No native VMA: this reservation is visible only through user_vm.
    try std.testing.expect(vm.reserveUserMapping(owner, base + 4096, 1, .linear_region, false));
    _ = try f.state.createMmioRegionFd(owner, .{ .device = 1, .paddr = physical + 4096, .user_va = base + 8192, .size = 4095 }, .{ .close = true }, .{}, 16);
    // No reservation or VMA: the present-PTE union must independently catch it.
    try std.testing.expect(vm.mapUserMmioOverlay(owner, base + 12288, physical + 8192, 4096, .{ .read = true }));
    const next = try f.syscall(sc.syscall_mmap, .{ 0, base + 4096, 4096, 0, flags, 0 });
    try std.testing.expectEqual(base + 16384, next);
    const table_ptr = f.state.getVmaTable(owner).?;
    const cursor = table_ptr.next_user_map_va;
    try std.testing.expectEqual(sc.syscall_err_invalid, try f.syscall(sc.syscall_mmap, .{ 0, base + 4096, 4096, 0, flags | v.mmap_fixed_noreplace, 0 }));
    try std.testing.expectEqual(cursor, table_ptr.next_user_map_va);
    try std.testing.expectEqual(first, try f.syscall(sc.syscall_mmap, .{ 0, first, 4096, 0, flags | v.mmap_fixed, 0 }));
    try std.testing.expectEqual(cursor, table_ptr.next_user_map_va);
    const moved = try f.syscall(sc.syscall_mremap, .{ first, 4096, 8192, v.mremap_maymove, 0, 0 });
    try std.testing.expectEqual(cursor, moved);
    const process_fd = try f.state.createProcessFd(owner, .{ .principal_raw = @intFromEnum(owner), .state = .active, .exit_code = 0 }, .{ .map_into = true, .close = true }, .{}, 16);
    var h: @import("syscalls.zig").Hooks = undefined;
    h.free_list = f.free_list;
    var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rax = sc.syscall_process_map;
    frame.rdi = process_fd;
    frame.rsi = 0;
    frame.rdx = abi.process_abi.process_map_anywhere_va;
    frame.r10 = 4096;
    frame.r8 = 0;
    frame.r9 = abi.process_abi.process_map_flag_anonymous | abi.process_abi.process_map_flag_private;
    const anywhere = @import("syscall/process.zig").dispatch(h, f.state, owner, &frame).?;
    try std.testing.expectEqual(moved + 8192, anywhere);
    const state_move_cursor = table_ptr.next_user_map_va;
    try std.testing.expectEqual(state_move_cursor, try f.state.mremapRangeWithFreeList(owner, next, 4096, 8192, 0, true, false, f.free_list));
    try std.testing.expectEqual(state_move_cursor + 8192, table_ptr.next_user_map_va);
    // An accepted empty hint preserves the unspecified-placement cursor.
    const hint = base + 0x10_0000;
    try std.testing.expectEqual(hint, try f.syscall(sc.syscall_mmap, .{ 0, hint, 4096, 0, flags, 0 }));
    try std.testing.expectEqual(state_move_cursor + 8192, table_ptr.next_user_map_va);
    vm.clearUserAddressSpace(owner);
    f.state.releasePrincipalNativeMemory(owner, f.free_list);
}


fn sharedZeroPage(pa: u64) bool {
    const bytes = kernel.PhysicalAccessTest.slice(u8, pa, 4096) orelse return false;
    @memset(bytes, 0);
    return true;
}
test "shared discard two AS aliases ACK and zero refault preserve identity" {
    const shared = @import("state/shared_discard.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();
    defer { _ = kernel.discard_pages.global.reclaim(); @import("memory/vmo_backing.zig").reclaimDeferred(); f.end(); }
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();
    defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 8192, .{ .map_read = true, .map_write = true, .revoke = true, .share = true, .close = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    for (0..2) |p| {
        const principal = kernel.processPrincipalFromIndex(p).?;
        _ = try f.state.mmapFdIntoProcess(owner, fd, principal, base, 8192, .{ .read = true, .write = true }, .{ .shared = true }, 0);
        const mapping = @import("user_copy.zig").resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, principal, base, true, false).?;
        try std.testing.expect(vm.mapNativeVmaFaultPage(principal, base, mapping));
    }
    f.state.zero_physical_page_hook = sharedZeroPage;
    const old = f.state.nativeVmoPagePaddr(ref, 0).?;
    @memset(kernel.PhysicalAccessTest.slice(u8, old, 4096).?, 0x7b);
    shared_ack_check = .{ .state = f.state, .ref = ref, .pa = old };
    defer shared_ack_check = null;
    try kernel.ReferenceCheck.check(f.state);
    flushes = 0;
    try std.testing.expect(try shared.discard(f.state, ref, &.{.{ .first_page = 0, .page_count = 1 }}, f.free_list));
    try std.testing.expectEqual(@as(usize, 2), flushes);
    try std.testing.expect(f.state.nativeVmoPagePaddr(ref, 0) == null);
    for (0..2) |p| try std.testing.expect(vm.lookupUserMappedPaddrForVa(kernel.processPrincipalFromIndex(p).?, base) == null);
    for (0..2) |p| {
        const principal = kernel.processPrincipalFromIndex(p).?;
        const mapping = @import("user_copy.zig").resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, principal, base, true, false).?;
        try std.testing.expect(vm.mapNativeVmaFaultPage(principal, base, mapping));
    }
    const fresh = f.state.nativeVmoPagePaddr(ref, 0).?;
    try std.testing.expect(fresh != old);
    try std.testing.expect(std.mem.allEqual(u8, kernel.PhysicalAccessTest.slice(u8, fresh, 4096).?, 0));
    try std.testing.expectEqual(vm.lookupUserMappedPaddrForVa(owner, base), vm.lookupUserMappedPaddrForVa(kernel.processPrincipalFromIndex(1).?, base));
    try kernel.ReferenceCheck.check(f.state);
}

test "shared discard range validation overflow ordering and limits" {
    const shared = @import("state/shared_discard.zig");
    try std.testing.expectEqual(@as(usize, 1024), try shared.validateRanges(&.{.{ .first_page = 0, .page_count = 1024 }}, 1024));
    for ([_]shared.Range{ .{ .first_page = 0, .page_count = 0 }, .{ .first_page = 0, .page_count = 1025 }, .{ .first_page = std.math.maxInt(u64), .page_count = 1 } }) |range|
        try std.testing.expectError(error.Invalid, shared.validateRanges(&.{range}, 1024));
    try std.testing.expectError(error.Invalid, shared.validateRanges(&.{ .{ .first_page = 1, .page_count = 2 }, .{ .first_page = 2, .page_count = 1 } }, 1024));
    try std.testing.expectError(error.Invalid, shared.validateRanges(&.{}, 1024));
    var many: [33]shared.Range = undefined;
    for (&many, 0..) |*range, i| range.* = .{ .first_page = i, .page_count = 1 };
    try std.testing.expectError(error.Invalid, shared.validateRanges(&many, 1024));
    try std.testing.expectEqual(@as(usize, 32), try shared.validateRanges(many[0..32], 1024));
    try std.testing.expectError(error.Invalid, shared.validateRanges(&.{.{ .first_page = 1024, .page_count = 1 }}, 1024));
    try std.testing.expectError(error.Invalid, shared.validateRanges(&.{ .{ .first_page = 2, .page_count = 1 }, .{ .first_page = 0, .page_count = 1 } }, 1024));
}

test "shared discard sparse index floor and consecutive final PTE withdrawal" {
    init();
    defer cleanup();
    try std.testing.expect(vm.lockAddressSpace(owner));
    try std.testing.expect(vm.withdrawSharedDiscardRange(owner, base, 4096));
    vm.unlockAddressSpace(owner);
    for (0..2048) |i| {
        const va = base + @as(u64, @intCast(i)) * (1 << 21);
        try std.testing.expect(vm.mapUserMmioOverlay(owner, va, physical, 4096, .{ .read = true }));
    }
    vm.shared_discard_visits = .{};
    // Remove every last PTE in consecutive PTs, forcing remove/reset of the
    // index nodes collected before the first write. The independent full scan
    // in the production test build checks occupancy and tree membership.
    const first = base + 512 * (1 << 21);
    try std.testing.expect(vm.lockAddressSpace(owner));
    try std.testing.expect(vm.withdrawSharedDiscardRange(owner, first, 4 * 1024 * 1024));
    vm.unlockAddressSpace(owner);
    try std.testing.expectEqual(@as(usize, 2), vm.shared_discard_visits.descriptors);
    try std.testing.expect(vm.shared_discard_visits.ptes <= 2048);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, first) == null);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, first + (1 << 21)) == null);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, first - (1 << 21)) != null);
    vm.shared_discard_visits = .{};
    try std.testing.expect(vm.lockAddressSpace(owner));
    // Start key is missing; floor precedes it, successor lies past end.
    try std.testing.expect(vm.withdrawSharedDiscardRange(owner, first, 4096));
    vm.unlockAddressSpace(owner);
    try std.testing.expectEqual(@as(usize, 0), vm.shared_discard_visits.descriptors);
    vm.shared_discard_visits = .{};
    const unaligned_pt = base + 100 * (1 << 21);
    try std.testing.expect(vm.lockAddressSpace(owner));
    try std.testing.expect(vm.withdrawSharedDiscardRange(owner, unaligned_pt + 4096, 4 * 1024 * 1024));
    vm.unlockAddressSpace(owner);
    try std.testing.expectEqual(@as(usize, 3), vm.shared_discard_visits.descriptors);
    try std.testing.expect(vm.shared_discard_visits.ptes <= 2048);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, unaligned_pt) != null);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, unaligned_pt + (1 << 21)) == null);
}

test "shared discard slot and descriptor writes match independent occupancy" {
    init();
    defer cleanup();
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    const descriptor = spaces[0].pt_store.descriptor(slot).?;
    writeFixturePte(&spaces[0], slot, 1, physical | 7);
    vm.PlacementTestSupport.writeAt(&spaces[0], descriptor, 2, physical | 5);
    try std.testing.expectEqual(@as(u16, 2), descriptor.user_present_count);
    vm.PlacementTestSupport.writeAt(&spaces[0], descriptor, 1, physical | 5);
    try std.testing.expectEqual(@as(u16, 2), descriptor.user_present_count);
    writeFixturePte(&spaces[0], slot, 1, 0);
    try std.testing.expectEqual(@as(u16, 1), descriptor.user_present_count);
    vm.PlacementTestSupport.writeAt(&spaces[0], descriptor, 2, 0);
    try std.testing.expectEqual(@as(u16, 0), descriptor.user_present_count);
    try std.testing.expect(!descriptor.assignment.linked);
    try spaces[0].pt_store.assignments.validate();
}

test "shared discard A admission retiring unwind and private range busy" {
    const shared = @import("state/shared_discard.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();
    defer { _ = kernel.discard_pages.global.reclaim(); @import("memory/vmo_backing.zig").reclaimDeferred(); f.end(); }
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();
    defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 4096, .{ .map_read = true, .map_write = true, .revoke = true, .share = true, .close = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    const ranges = &.{shared.Range{ .first_page = 0, .page_count = 1 }};
    try std.testing.expect(try shared.discard(f.state, ref, ranges, f.free_list)); // A=0
    for (0..5) |p| {
        const principal = kernel.processPrincipalFromIndex(p).?;
        _ = try f.state.mmapFdIntoProcess(owner, fd, principal, base, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
        if (p < 4) {
            try std.testing.expect(try shared.discard(f.state, ref, ranges, f.free_list));
            try std.testing.expectEqual(p + 1, shared.test_work.locked);
            try std.testing.expectEqual(p + 1, shared.test_work.released);
        }
    }
    try std.testing.expectError(error.Invalid, shared.discard(f.state, ref, ranges, f.free_list));
    try kernel.ReferenceCheck.check(f.state);
}

test "shared PTE rejection slot" {
    init();
    defer cleanup();
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    vm.PlacementTestSupport.writePte(&spaces[0], slot, 0, physical | 1);
}
test "shared PTE rejection descriptor" {
    init();
    defer cleanup();
    const slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    vm.PlacementTestSupport.writeAt(&spaces[0], spaces[0].pt_store.descriptor(slot).?, 0, physical | 1);
}

test "shared discard view blocks only intersected range and generic install rejects" {
    const shared = @import("state/shared_discard.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();
    defer { _ = kernel.discard_pages.global.reclaim(); @import("memory/vmo_backing.zig").reclaimDeferred(); f.end(); }
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();
    defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 8192, .{ .map_read = true, .map_write = true, .revoke = true, .share = true, .close = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    const a = (try f.state.allocPhysicalPage(f.free_list)).paddr;
    const b = (try f.state.allocPhysicalPage(f.free_list)).paddr;
    try f.state.installNativeVmoPages(ref, 0, &.{ a, b }, f.free_list);
    const view = try f.state.createNativePageView(ref, 2);
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.installNativeVmoPages(view, 0, &.{a}, f.free_list));
    try f.state.installNativeVmoPageViewPages(view, 0, &.{ 0, 0 }, f.free_list);
    const ranges = &.{ shared.Range{ .first_page = 0, .page_count = 1 }, shared.Range{ .first_page = 1, .page_count = 1 } };
    try std.testing.expect(!try shared.discard(f.state, ref, ranges, f.free_list));
    try std.testing.expectEqual(@as(?u64, a), f.state.nativeVmoPagePaddr(ref, 0));
    try std.testing.expect(f.state.nativeVmoPagePaddr(ref, 1) == null);
    f.state.releaseNativeVmoWithFreeList(view, f.free_list);
    try std.testing.expect(try shared.discard(f.state, ref, ranges, f.free_list));
    try std.testing.expect(f.state.nativeVmoPagePaddr(ref, 0) == null);
}

test "shared discard eligibility admission leaves backing and PTE unchanged" {
    const shared = @import("state/shared_discard.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();
    defer { _ = kernel.discard_pages.global.reclaim(); @import("memory/vmo_backing.zig").reclaimDeferred(); f.end(); }
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();
    defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 4096, .{ .map_read = true, .map_write = true, .revoke = true, .share = true, .close = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    _ = try f.state.mmapFd(owner, fd, base, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
    const mapping = @import("user_copy.zig").resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, owner, base, true, false).?;
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, mapping));
    const pa = f.state.nativeVmoPagePaddr(ref, 0).?;
    const slot = f.state.nativeVmoSlot(ref).?;
    const ranges = &.{shared.Range{ .first_page = 0, .page_count = 1 }};
    for (0..11) |mode| {
        if (mode == 3) continue; // Cached WB ranges are covered by stage5.
        switch (mode) {
            0 => slot.zero_on_demand = false,
            1 => slot.kernel_edges = 1,
            2 => slot.non_view_children = 1,
            3 => slot.ram_cache_state = .cached,
            4 => slot.ram_cache_state = .retiring,
            5 => slot.pending_data_return = f.free_list,
            6 => slot.kind = .pager,
            7 => slot.kind = .page_view,
            8 => slot.kind = .device_memory,
            9 => slot.kind = .kernel_page,
            10 => slot.kind = .thread_page,
            else => unreachable,
        }
        try std.testing.expectError(error.Invalid, shared.discard(f.state, ref, ranges, f.free_list));
        slot.zero_on_demand = true;slot.kernel_edges = 0;slot.non_view_children = 0;slot.ram_cache_state = .wb;slot.pending_data_return = null;slot.kind = .anonymous;
        try std.testing.expectEqual(@as(?u64, pa), f.state.nativeVmoPagePaddr(ref, 0));
        try std.testing.expectEqual(@as(?u64, pa), vm.lookupUserMappedPaddrForVa(owner, base));
    }
    // Failure after acquiring the first AS must release its recursive loan.
    const other = kernel.processPrincipalFromIndex(1).?;
    _ = try f.state.mmapFdIntoProcess(owner, fd, other, base, 4096, .{ .read = true }, .{ .shared = true }, 0);
    spaces[1].retiring = true;
    try std.testing.expectError(error.NotReady, shared.discard(f.state, ref, ranges, f.free_list));
    spaces[1].retiring = false;
    try std.testing.expectEqual(@as(usize, 2), shared.test_work.lock_attempts);
    try std.testing.expectEqual(@as(usize, 1), shared.test_work.locked);
    try std.testing.expectEqual(@as(usize, 1), shared.test_work.released);
    try std.testing.expectEqual(@as(usize, 0), spaces[0].borrowers);
    try std.testing.expectEqual(@as(usize, 0), spaces[1].borrowers);
    try std.testing.expectEqual(@as(usize, 0), spaces[0].lock_state.depth);
    try std.testing.expectEqual(@as(?u64, pa), f.state.nativeVmoPagePaddr(ref, 0));
    const entry = @constCast(f.state.vmaEntryForVaConst(owner, base).?);
    entry.flags.private = true;
    try std.testing.expect(!try shared.discard(f.state, ref, ranges, f.free_list));
    entry.flags.private = false;
    entry.flags.fork_cow = true;
    try std.testing.expect(!try shared.discard(f.state, ref, ranges, f.free_list));
    entry.flags.fork_cow = false;
    const pin = try f.state.createDmaMappingFd(owner, .{ .device = 0x1001, .user_va = base, .iova = pa, .size = 4096 }, .{ .close = true }, .{}, 16);
    _ = pin;
    try std.testing.expect(!try shared.discard(f.state, ref, ranges, f.free_list));
    try std.testing.expectEqual(@as(?u64, pa), f.state.nativeVmoPagePaddr(ref, 0));
}

test "shared discard deferred retries at actual ordinary dispatcher exit after VMO lifetime" {
    const backing = @import("memory/vmo_backing.zig");
    const storage = @import("memory/owned_storage.zig");
    const sys = @import("syscalls.zig");
    const scheduler = @import("scheduler.zig").connection;
    const Probe = struct {
        var ready = true;
        fn notify() void {}
        fn write(_: []const u8) void {}
        fn number(_: u64) void {}
        fn label(_: kernel.PrincipalId) []const u8 { return "test"; }
        fn release(context: *anyopaque, grant: storage.PhysicalExtent) bool {
            @import("sync/lock_diagnostics.zig").assertRootEmpty();
            const issuer: *storage.TestAllocator = @ptrCast(@alignCast(context));
            return issuer.interface().release(context, grant);
        }
    };
    var f = try MmioRetirementFixture.start();defer { _ = kernel.discard_pages.global.reclaim(); @import("memory/vmo_backing.zig").reclaimDeferred(); f.end(); }
    try scheduler.PiTestSupport.start();defer scheduler.PiTestSupport.end();
    const clock_state = @import("clockevent.zig").testInstallNotifier(Probe.notify);
    defer @import("clockevent.zig").testRestoreState(clock_state);
    var issuer: storage.TestAllocator = .{};defer issuer.deinit();
    var allocator = issuer.interface();allocator.release = Probe.release;
    var store: backing.Store = .{};
    const ref = store.init(77);
    try store.prepare(ref, 0, allocator);
    sys.KernelLockTestSupport.lock();
    store.putLocked(0, 4096);store.putLocked(0, 0);
    store.pruneEmptyDeferred(ref, 0);
    _ = store.clear(ref);
    backing.reclaim();
    try std.testing.expectEqual(@as(usize, 0), issuer.returns);
    sys.KernelLockTestSupport.unlock();
    var h: sys.Hooks = undefined;
    h.state=f.state;h.free_list=f.free_list;h.kernel_state_ready=&Probe.ready;
    h.write=Probe.write;h.print_hex=Probe.number;h.print_number=Probe.number;h.principal_label=Probe.label;
    var frame=std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    issuer.fail_return = true;
    frame.rax=@import("syscall/numbers.zig").syscall_fd_close;frame.rdi=60000;
    _ = sys.KernelLockTestSupport.dispatchBody(h,&frame);
    try std.testing.expect(backing.hasDeferred());
    const attempted = issuer.returns;
    frame.rax=@import("syscall/numbers.zig").syscall_vmo_discard;frame.rdx=0;frame.r10=0;
    try std.testing.expectEqual(@import("syscall/numbers.zig").syscall_err_invalid, sys.KernelLockTestSupport.dispatchBody(h,&frame));
    try std.testing.expectEqual(attempted, issuer.returns); // Preflight exits do not retry.
    issuer.fail_return = false;
    frame.rax=@import("syscall/numbers.zig").syscall_fd_close;
    _ = sys.KernelLockTestSupport.dispatchBody(h,&frame);
    try std.testing.expect(!backing.hasDeferred());
    try std.testing.expectEqual(@as(usize, 0), issuer.active());
}

var shared_input_ranges: [1]@import("kernel_abi_root").fd_abi.VmoDiscardRange = .{.{ .first_page = 0, .page_count = 1 }};
var shared_input_copies: usize = 0;
fn sharedCopyRanges(_: kernel.PrincipalId, va: u64, out: []u8) bool {
    if (va != 0x1000 or out.len != @sizeOf(@TypeOf(shared_input_ranges))) return false;
    shared_input_copies += 1;
    @memcpy(out, std.mem.asBytes(&shared_input_ranges));
    return true;
}
test "shared discard dispatch WRITE REVOKE authority and single input copy" {
    const sc = @import("syscall/numbers.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();defer { _ = kernel.discard_pages.global.reclaim(); @import("memory/vmo_backing.zig").reclaimDeferred(); f.end(); }
    k.lock();defer k.unlock();
    for ([_]kernel.FdRights{ .{ .read = true }, .{ .map_write = true }, .{ .revoke = true }, .{ .map_write = true, .revoke = true }, .{ .write = true, .revoke = true } }, 0..) |rights, i| {
        const fd = try f.state.createZeroOnDemandVmoFd(owner, 4096, rights, .{}, 16);
        var h: @import("syscalls.zig").Hooks = undefined;
        h.free_list = f.free_list;h.copy_user_bytes_from_va = sharedCopyRanges;
        var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
        frame.rax=sc.syscall_vmo_discard;frame.rdi=fd;frame.rsi=0x1000;frame.rdx=1;
        shared_input_copies = 0;
        const status = @import("syscall/fd.zig").dispatch(h, f.state, owner, &frame).?;
        try std.testing.expectEqual(if (i == 4) sc.syscall_ok else sc.syscall_err_invalid, status);
        try std.testing.expectEqual(@as(usize, if (i == 4) 1 else 0), shared_input_copies);
    }
}

test "shared discard second AS withdrawal failure preserves original backing" {
    const shared = @import("state/shared_discard.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();defer { _ = kernel.discard_pages.global.reclaim(); @import("memory/vmo_backing.zig").reclaimDeferred(); f.end(); }
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 4096, .{ .write = true, .revoke = true, .map_read = true, .map_write = true, .share = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    for (0..2) |p| {
        const principal = kernel.processPrincipalFromIndex(p).?;
        _ = try f.state.mmapFdIntoProcess(owner, fd, principal, base, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
        const mapping = @import("user_copy.zig").resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, principal, base, true, false).?;
        try std.testing.expect(vm.mapNativeVmaFaultPage(principal, base, mapping));
    }
    const old = f.state.nativeVmoPagePaddr(ref, 0).?;
    vm.test_shared_fail_principal = kernel.processPrincipalFromIndex(1).?;defer vm.test_shared_fail_principal = null;
    try std.testing.expect(!try shared.discard(f.state, ref, &.{.{ .first_page = 0, .page_count = 1 }}, f.free_list));
    try std.testing.expectEqual(@as(?u64, old), f.state.nativeVmoPagePaddr(ref, 0));
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, base) == null);
    try std.testing.expectEqual(@as(?u64, old), vm.lookupUserMappedPaddrForVa(kernel.processPrincipalFromIndex(1).?, base));
    const mapping = @import("user_copy.zig").resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, owner, base, true, false).?;
    try std.testing.expectEqual(old, mapping.paddr);
}

test "shared discard alias removal oracle preserves surviving overlapping carrier" {
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 4096, .{ .map_read = true, .map_write = true, .revoke = true, .write = true, .close = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    const pa = (try f.state.allocPhysicalPage(f.free_list)).paddr;
    try f.state.installNativeVmoPages(ref, 0, &.{pa}, f.free_list);
    for (0..3) |i| _ = try f.state.mmapFd(owner, fd, base + i * 8192, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
    try f.state.closeFdWithFreeList(owner, fd, f.free_list);
    try kernel.ReferenceCheck.check(f.state);
    try std.testing.expectEqual(@import("syscall/numbers.zig").syscall_ok, try f.syscall(@import("syscall/numbers.zig").syscall_munmap, .{ base + 8192, 4096, 0, 0, 0, 0 }));
    try kernel.ReferenceCheck.check(f.state);
    try std.testing.expectEqual(@as(?u64, pa), f.state.nativeVmoPagePaddr(ref, 0));
}

test "shared discard W exact admission and VR cap precede mutation" {
    const shared = @import("state/shared_discard.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();defer f.end();
    k.lock();defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 1024 * 4096, .{ .write = true, .revoke = true, .map_read = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    for (0..3) |i| _ = try f.state.mmapFd(owner, fd, base + i * 8 * 1024 * 1024, 1024 * 4096, .{ .read = true }, .{ .shared = true }, 0);
    try std.testing.expect(try shared.discard(f.state, ref, &.{.{ .first_page = 0, .page_count = 1024 }}, f.free_list));
    // 1024 backing pages + three complete aliases + one extra alias page.
    _ = try f.state.mmapFd(owner, fd, base + 32 * 1024 * 1024, 4096, .{ .read = true }, .{ .shared = true }, 0);
    try std.testing.expectError(error.Invalid, shared.discard(f.state, ref, &.{.{ .first_page = 0, .page_count = 1024 }}, f.free_list));
    const other_fd = try f.state.createZeroOnDemandVmoFd(owner, 32 * 4096, .{ .write = true, .revoke = true, .map_read = true }, .{}, 16);
    const other_ref = f.state.nativeVmoRefForFd(owner, other_fd).?;
    var ranges: [32]shared.Range = undefined;
    for (&ranges, 0..) |*range, i| range.* = .{ .first_page = i, .page_count = 1 };
    for (0..33) |i| {
        _ = try f.state.mmapFd(owner, other_fd, base + 64 * 1024 * 1024 + i * 8192, 4096, .{ .read = true }, .{ .shared = true }, 0);
        if (i == 31) try std.testing.expect(try shared.discard(f.state, other_ref, &ranges, f.free_list));
    }
    try std.testing.expectError(error.Invalid, shared.discard(f.state, other_ref, &ranges, f.free_list));
}

test "shared alias rejection without K" {
    var f = try MmioRetirementFixture.start();defer f.end();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 4096, .{ .map_read = true }, .{}, 16);
    _ = try f.state.mmapFd(owner, fd, base, 4096, .{ .read = true }, .{ .shared = true }, 0);
}
test "shared descriptor rejection without AS loan" {
    init();defer cleanup();
    _ = vm.withdrawSharedDiscardRange(owner, base, 4096);
}

test "shared discard actual resolver waits for target AS and refaults after commit" {
    const shared = @import("state/shared_discard.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    const Worker = struct {
        state: *kernel.KernelState,
        fl: *kernel.FreePageList,
        entered: bool = false,
        done: bool = false,
        pa: ?u64 = null,
        fn run(self: *@This()) void {
            @import("root").setTestLockDiagnosticsCpu(1);
            @atomicStore(bool, &self.entered, true, .release);
            if (vm.lockAddressSpace(owner)) {
                defer vm.unlockAddressSpace(owner);
                if (@import("user_copy.zig").resolveNativeVmaFaultMappingWithAddressSpaceLocked(self.state, self.fl, owner, base, true, false)) |mapping| {
                    if (vm.mapNativeVmaFaultPage(owner, base, mapping)) self.pa = mapping.paddr;
                }
            }
            @atomicStore(bool, &self.done, true, .release);
        }
    };
    var f = try MmioRetirementFixture.start();
    defer { _ = kernel.discard_pages.global.reclaim(); @import("memory/vmo_backing.zig").reclaimDeferred(); f.end(); }
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    f.state.zero_physical_page_hook = sharedZeroPage;
    k.lock();defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 4096, .{ .write = true, .revoke = true, .map_read = true, .map_write = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    _ = try f.state.mmapFd(owner, fd, base, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
    const initial = @import("user_copy.zig").resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, owner, base, true, false).?;
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, initial));
    try std.testing.expect(vm.lockAddressSpace(owner));
    var worker = Worker{ .state = f.state, .fl = f.free_list };
    const thread = std.Thread.spawn(.{}, Worker.run, .{&worker}) catch |err| { vm.unlockAddressSpace(owner); return err; };
    while (!@atomicLoad(bool, &worker.entered, .acquire)) std.atomic.spinLoopHint();
    const result = shared.discard(f.state, ref, &.{.{ .first_page = 0, .page_count = 1 }}, f.free_list);
    const blocked = !@atomicLoad(bool, &worker.done, .acquire);
    vm.unlockAddressSpace(owner);
    thread.join();
    try std.testing.expect(try result);
    try std.testing.expect(blocked);
    try std.testing.expect(worker.pa != null and worker.pa != initial.paddr);
    try std.testing.expectEqual(worker.pa, f.state.nativeVmoPagePaddr(ref, 0));
    try std.testing.expect(std.mem.allEqual(u8, kernel.PhysicalAccessTest.slice(u8, worker.pa.?, 4096).?, 0));
}

test "shared discard AS directory growth adds no unrelated visits" {
    const shared = @import("state/shared_discard.zig");
    const address = @import("memory/address_space.zig");
    const k = @import("syscalls.zig").KernelLockTestSupport;
    var f = try MmioRetirementFixture.start();defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 4096, .{ .map_read = true, .write = true, .revoke = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    for (0..3) |i| _ = try f.state.mmapFd(owner, fd, base + i * 8192, 4096, .{ .read = true }, .{ .shared = true }, 0);
    const ranges = &.{shared.Range{ .first_page = 0, .page_count = 1 }};
    @atomicStore(usize, &address.test_directory_visits, 0, .monotonic);
    try std.testing.expect(try shared.discard(f.state, ref, ranges, f.free_list));
    const before = @atomicLoad(usize, &address.test_directory_visits, .monotonic);
    try std.testing.expectEqual(@as(usize, 1), shared.test_work.locked);
    const DirectoryRam = struct { var bytes: [128 * 1024]u8 align(4096) = undefined; };
    var directory_fl: kernel.FreePageList = .{};
    const directory_pa = @intFromPtr(&DirectoryRam.bytes);
    try directory_fl.installRegions(&.{.{ .id = 101, .start = directory_pa, .end = directory_pa + DirectoryRam.bytes.len }});
    try directory_fl.seedContiguousRange(directory_pa, DirectoryRam.bytes.len / 4096);
    try std.testing.expect(table.ensureCapacity(4096, &directory_fl));
    defer {
        // No extra AS body was published and every directory loan ended.
        // Unpublish the host fixture directory before returning its grant.
        table.extra_slots = undefined;
        @atomicStore(usize, &table.capacity_value, spaces.len, .release);
        table.directory_storage.retireAll() catch unreachable;
        table.directory_storage.reclaimRetiredAfterBorrowExclusion() catch unreachable;
    }
    @atomicStore(usize, &address.test_directory_visits, 0, .monotonic);
    try std.testing.expect(try shared.discard(f.state, ref, ranges, f.free_list));
    try std.testing.expectEqual(before, @atomicLoad(usize, &address.test_directory_visits, .monotonic));
    try std.testing.expectEqual(@as(usize, 1), shared.test_work.locked);
}

test "shared discard actual dispatcher keeps pending and deferred return origins separate" {
    const backing = @import("memory/vmo_backing.zig");
    const storage = @import("memory/owned_storage.zig");
    const sys = @import("syscalls.zig");
    const scheduler = @import("scheduler.zig").connection;
    const Origin = struct {
        issuer: *storage.TestAllocator,
        deferred: bool,
        reject: bool = true,
        calls: usize = 0,
        fn acquire(context: *anyopaque, pages: usize) ?storage.MappedExtent {
            const self: *@This() = @ptrCast(@alignCast(context));
            const allocator = self.issuer.interface();
            return allocator.acquire(allocator.context, pages);
        }
        fn release(context: *anyopaque, grant: storage.PhysicalExtent) bool {
            const self: *@This() = @ptrCast(@alignCast(context));
            const diagnostics = @import("sync/lock_diagnostics.zig");
            if (self.deferred) diagnostics.assertRootEmpty() else diagnostics.assertKernelStateHeld();
            self.calls += 1;
            if (self.reject) return false;
            const allocator = self.issuer.interface();
            return allocator.release(allocator.context, grant);
        }
        fn interface(self: *@This()) storage.Allocator { return .{ .context = self, .acquire = acquire, .release = release }; }
    };
    const Probe = struct {
        var ready = true;
        fn notify() void {}
        fn write(_: []const u8) void {}
        fn number(_: u64) void {}
        fn label(_: kernel.PrincipalId) []const u8 { return "test"; }
    };
    var f = try MmioRetirementFixture.start();defer f.end();
    try scheduler.PiTestSupport.start();defer scheduler.PiTestSupport.end();
    const clock_state = @import("clockevent.zig").testInstallNotifier(Probe.notify);
    defer @import("clockevent.zig").testRestoreState(clock_state);
    var issuer: storage.TestAllocator = .{};defer issuer.deinit();
    var delayed = Origin{ .issuer = &issuer, .deferred = true };
    var immediate = Origin{ .issuer = &issuer, .deferred = false };
    var stores = [_]backing.Store{ .{}, .{} };
    const refs = [_]backing.Ref{ stores[0].init(1), stores[1].init(2) };
    try stores[0].prepare(refs[0], 0, delayed.interface());
    try stores[1].prepare(refs[1], 0, immediate.interface());
    sys.KernelLockTestSupport.lock();
    stores[0].pruneEmptyDeferred(refs[0], 0);
    _ = stores[0].clear(refs[0]);
    _ = stores[1].clear(refs[1]);
    try std.testing.expectEqual(@as(usize, 0), delayed.calls);
    try std.testing.expect(backing.hasPending() and backing.hasDeferred());
    sys.KernelLockTestSupport.unlock();
    var h: sys.Hooks = undefined;
    h.state=f.state;h.free_list=f.free_list;h.kernel_state_ready=&Probe.ready;
    h.write=Probe.write;h.print_hex=Probe.number;h.print_number=Probe.number;h.principal_label=Probe.label;
    var frame=std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rax=@import("syscall/numbers.zig").syscall_fd_close;frame.rdi=60000;
    _ = sys.KernelLockTestSupport.dispatchBody(h,&frame);
    try std.testing.expect(delayed.calls != 0 and immediate.calls != 0);
    try std.testing.expect(backing.hasPending() and backing.hasDeferred());
    delayed.reject=false;immediate.reject=false;
    frame.rax=@import("syscall/numbers.zig").syscall_fd_close;
    _ = sys.KernelLockTestSupport.dispatchBody(h,&frame);
    try std.testing.expect(!backing.hasPending() and !backing.hasDeferred());
    try std.testing.expectEqual(@as(usize, 0), issuer.active());
}

// Malformed supervisor leaves deliberately bypass the production present=>user
// invariant. Count only present+user, as before stage2, and remove an old user
// leaf from the index before forging its supervisor replacement.
fn writeFixturePte(space: *vm.UserAddressSpace, slot: usize, index: usize, value: u64) void {
    if (value & 5 != 1) {
        vm.PlacementTestSupport.writePte(space, slot, index, value);
        return;
    }
    if (space.ptPage(slot)[index] & 5 == 5)
        vm.PlacementTestSupport.writePte(space, slot, index, 0);
    space.ptPage(slot)[index] = value;
}

// Exercise the real boot page-tracking helper, including its FD close, with
// the public boot K pair before syscall wiring. Host tables replace hardware;
// full bootfs/ELF loading and native IPI progress are checked by the QEMU script.
fn bootTrackedPage(f: *MmioRetirementFixture, address: u64) !void {
    const page = try f.state.allocPhysicalPage(f.free_list);
    @import("boot/process_factory.zig").trackMappedNativePageOrHalt(
        f.state, owner, address, page, true, false, "boot-test", "page", f.free_list,
    );
}

test "boot K construction and failure return release" {
    const d = @import("sync/lock_diagnostics.zig");
    const sys = @import("syscalls.zig");
    var f = try MmioRetirementFixture.start();
    defer f.end();
    try std.testing.expect(d.enabled);
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 32 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 32);
    d.assertRootEmpty();
    sys.lockKernelStateForBoot();
    const result = bootTrackedPage(&f, base);
    sys.unlockKernelStateForBoot();
    d.assertRootEmpty();
    try result;
    // A second acquisition also detects a leaked/nonrecursive K hold.
    sys.lockKernelStateForBoot();
    // Reproduce the extra bootstrap stack pages' tracking contract.
    const second = bootTrackedPage(&f, base + 4096);
    sys.unlockKernelStateForBoot();
    d.assertRootEmpty();
    try second;
    // Physical exhaustion is a recoverable host prefix failure. It must
    // still release K before the caller can reclaim or publish dispatch.
    sys.lockKernelStateForBoot();
    var empty: kernel.FreePageList = .{};
    const failure = f.state.allocPhysicalPage(&empty);
    sys.unlockKernelStateForBoot();
    d.assertRootEmpty();
    try std.testing.expectError(error.OutOfFreePages, failure);
    sys.lockKernelStateForBoot();
    f.state.releasePrincipalNativeMemory(owner, f.free_list);
    sys.unlockKernelStateForBoot();
    d.assertRootEmpty();
    try std.testing.expectEqual(@as(usize, 32), f.free_list.pageCount());
}

test "boot K mutation without hold rejects native alias publication" {
    var f = try MmioRetirementFixture.start();
    defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 32 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 32);
    // Same real boot call as above, with only the outer K pair removed.
    try bootTrackedPage(&f, base);
}

const Stage4b = struct {
    const copy = @import("user_copy.zig");
    const backing = @import("memory/vmo_backing.zig");
    var current: *MmioRetirementFixture = undefined;
    var zero_calls: usize = 0;
    var zero_mode: enum { normal, fail, retry_once, retry_always, fail_second } = .normal;
    fn zero(_: u64) bool {
        zero_calls += 1;
        if (zero_mode == .fail or (zero_mode == .fail_second and zero_calls == 2)) return false;
        if (zero_mode == .retry_always or (zero_mode == .retry_once and zero_calls == 1)) {
            const entry = current.state.getVmaTable(owner).?.entryForVa(base).?;
            entry.vmo_offset = if (entry.vmo_offset == 0) 4096 else 0;
        }
        return true;
    }
    fn setup(f: *MmioRetirementFixture) !void {
        current = f;
        zero_calls = 0;
        zero_mode = .normal;
        var hooks: copy.Hooks = undefined;
        hooks.state = f.state;
        hooks.free_list = f.free_list;
        copy.init(hooks);
        f.state.zero_physical_page_hook = zero;
    }
    fn map(f: *MmioRetirementFixture, va: u64, pages: usize, private: bool) !kernel.NativeVmoRef {
        const fd = try f.state.createZeroOnDemandVmoFd(owner, pages * 4096, .{ .close = true, .map_read = true, .map_write = true }, .{}, 0);
        _ = try f.state.mmapFd(owner, fd, va, pages * 4096, .{ .read = true, .write = true }, .{ .shared = !private, .private = private }, 0);
        return f.state.nativeVmoRefForFd(owner, fd).?;
    }
    fn finish(f: *MmioRetirementFixture) void {
        vm.clearUserAddressSpace(owner);
        f.state.releasePrincipalNativeMemory(owner, f.free_list);
        backing.test_allocator = null;
    }
};

test "stage4b populate PMM zeroing TableFull invalid and partial residency" {
    const c = Stage4b.copy;
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    try Stage4b.setup(&f);
    defer Stage4b.finish(&f);
    const ref = try Stage4b.map(&f, base, 2, false);
    _ = try Stage4b.map(&f, base + 16384, 1, true);
    const saved = f.free_list.*;
    f.free_list.* = .{};
    try std.testing.expect(c.populateUserRange(owner, base, 4096, true) == .out_of_memory);
    try std.testing.expect(c.probeUserRange(owner, base, 4096, true) == .invalid_address);
    try std.testing.expect(c.populateUserRange(owner, base + 16384, 4096, false) == .invalid_address);
    f.free_list.* = saved;
    Stage4b.zero_mode = .fail;
    const before = f.free_list.pageCount();
    try std.testing.expect(c.populateUserRange(owner, base, 4096, true) == .invalid_address);
    try std.testing.expectEqual(before, f.free_list.pageCount());
    // Force the actual ensure-store TableFull guard, not allocator exhaustion.
    const slot = f.state.nativeVmoSlot(ref).?;
    const store_owner = slot.page_store_owner;
    slot.page_store_owner = 0;
    slot.has_page_store = false;
    Stage4b.zero_mode = .normal;
    try std.testing.expectError(error.TableFull, kernel.KernelState.ensureNativeVmoPageStore(slot));
    try std.testing.expect(c.populateUserRange(owner, base, 4096, true) == .invalid_address);
    slot.page_store_owner = store_owner;
    try std.testing.expectEqual(before, f.free_list.pageCount());
    Stage4b.zero_calls = 0;
    Stage4b.zero_mode = .fail_second;
    try std.testing.expect(c.populateUserRange(owner, base, 8192, true) == .invalid_address);
    try std.testing.expect(vm.lookupUserMappedPaddrForVa(owner, base) != null);
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, base + 4096));
    try std.testing.expect(c.populateUserRange(owner, base + 8192, 4096, false) == .invalid_address);
    try std.testing.expect(c.populateUserRange(owner, std.math.maxInt(u64), 2, false) == .invalid_address);
}

test "stage4b populate backing directory and leaf OOM return candidate" {
    const storage = @import("memory/owned_storage.zig");
    // Acquisitions 1..5 are directory nodes; acquisition 6 is the leaf.
    for (1..7) |failure| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        var issuer: storage.TestAllocator = .{ .fail_at = failure };
        defer issuer.deinit();
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
        try f.free_list.seedContiguousRange(physical, 128);
        try Stage4b.setup(&f);
        defer Stage4b.finish(&f);
        _ = try Stage4b.map(&f, base, 1, false);
        Stage4b.backing.test_allocator = issuer.interface();
        const before = f.free_list.pageCount();
        const result = Stage4b.copy.populateUserRange(owner, base, 4096, true);
        try std.testing.expectEqual(failure, issuer.calls);
        try std.testing.expect(result == .out_of_memory);
        try std.testing.expectEqual(before, f.free_list.pageCount());
        try std.testing.expectEqual(@as(usize, 0), issuer.active());
        issuer.fail_at = 0;
        try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 4096, true) == .resident);
    }
}

test "stage4b populate PT chunk bank and page OOM persists on ready retry" {
    for (1..10) |failure| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
        try f.free_list.seedContiguousRange(physical, 128);
        try Stage4b.setup(&f);
        defer Stage4b.finish(&f);
        const ref = try Stage4b.map(&f, base, 1, false);
        const before = pt_live_pages;
        pt_fail_at = pt_alloc_calls + failure;
        try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 4096, true) == .out_of_memory);
        try std.testing.expectEqual(before, pt_live_pages);
        const pa = f.state.nativeVmoPagePaddr(ref, 0).?;
        try std.testing.expect(pa != 0);
        const remaining = f.free_list.pageCount();
        for (0..2) |_| {
            pt_fail_at = pt_alloc_calls + 1;
            try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 4096, true) == .out_of_memory);
            try std.testing.expectEqual(pa, f.state.nativeVmoPagePaddr(ref, 0).?);
            try std.testing.expectEqual(remaining, f.free_list.pageCount());
        }
        pt_fail_at = 0;
        try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 4096, true) == .resident);
    }
}

test "stage4b populate commit revalidation retries and returns candidates" {
    for ([_]bool{ false, true }) |exhaust| {
        var f = try MmioRetirementFixture.start();
        defer f.end();
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
        try f.free_list.seedContiguousRange(physical, 128);
        try Stage4b.setup(&f);
        defer Stage4b.finish(&f);
        const ref = try Stage4b.map(&f, base, 2, false);
        Stage4b.zero_mode = if (exhaust) .retry_always else .retry_once;
        const before = f.free_list.pageCount();
        const result = Stage4b.copy.populateUserRange(owner, base, 4096, true);
        try std.testing.expectEqual(@as(usize, 2), Stage4b.zero_calls);
        if (exhaust) {
            try std.testing.expect(result == .invalid_address);
            try std.testing.expectEqual(before, f.free_list.pageCount());
        } else {
            try std.testing.expect(result == .resident);
            try std.testing.expectEqual(before - 1, f.free_list.pageCount());
            try std.testing.expectEqual(@as(?u64, 0), f.state.nativeVmoResolvedPagePaddrOrZero(ref, 0));
            try std.testing.expect(f.state.nativeVmoPagePaddr(ref, 1).? != 0);
        }
    }
}

test "stage4b populate 33 excluded pages mixed ranges private fork and cache denial" {
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    try Stage4b.setup(&f);
    defer Stage4b.finish(&f);
    _ = try Stage4b.map(&f, base, 33, true);
    _ = try Stage4b.map(&f, base + 33 * 4096, 1, false);
    _ = try Stage4b.map(&f, base + 34 * 4096, 1, true);
    Stage4b.copy.beginSyscallCopyTracking(owner);
    defer _ = Stage4b.copy.takeSyscallCopyAbsent();
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 33 * 4096, true) == .resident);
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 35 * 4096, true) == .resident);
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 35 * 4096, true) == .resident);
    // Exactly one coverage slot per whole range, even with mixed eligibility.
    Stage4b.copy.beginSyscallCopyTracking(owner);
    for (0..32) |_| try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 35 * 4096, true) == .resident);
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 35 * 4096, true) == .invalid_address);
    Stage4b.copy.beginSyscallCopyTracking(owner);
    const child = kernel.processPrincipalFromIndex(1).?;
    const hole = base + (1 << 21);
    _ = try Stage4b.map(&f, hole, 1, true);
    try f.state.cloneVmaTableForFork(owner, child);
    f.state.markForkCowVmasCommitted(owner);
    defer {
        vm.clearUserAddressSpace(child);
        f.state.releasePrincipalNativeMemory(child, f.free_list);
    }
    try std.testing.expect(Stage4b.copy.populateUserRange(child, hole, 4096, true) == .resident);
    try std.testing.expect(vm.lockAddressSpace(child));
    const writable = vm.lookupUserPhysicalPageWithAddressSpaceLocked(child, .fromInt(hole), true, false) != null;
    vm.unlockAddressSpace(child);
    try std.testing.expect(writable);
    const ref = try Stage4b.map(&f, hole + 4096, 1, false);
    const pa = (try f.state.allocPhysicalPage(f.free_list)).paddr;
    _ = try f.state.resolveOrInstallNativeVmoPage(ref, 0, pa, f.free_list);
    const policy = @import("memory/ram_cache_policy.zig");
    const spans = [_]policy.Span{.{ .base = pa, .bytes = 4096, .owner = 9, .mode = .wc, .pat_slot = 4 }};
    const cache_snapshot: policy.Snapshot = .{ .pending = &spans };
    Stage4b.copy.publishRamCacheSnapshot(&cache_snapshot);
    defer Stage4b.copy.publishRamCacheSnapshot(null);
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, hole + 4096, 4096, true) == .invalid_address);
}

test "stage4b populate real pager absence shares range probe" {
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    try Stage4b.setup(&f);
    defer Stage4b.finish(&f);
    const port = try f.state.createPagerPortFd(owner, .{}, 16);
    const fd = try f.state.createPagerVmoFd(owner, 4096, .{ .close = true, .map_read = true, .map_write = true, .pager_attach = true }, .{}, 16);
    _ = try f.state.attachPagerVmo(owner, port, fd, 1);
    const client = kernel.processPrincipalFromIndex(1).?;
    _ = try f.state.mmapFdIntoProcess(owner, fd, client, base, 4096, .{ .read = true, .write = true }, .{ .private = true }, 0);
    defer {
        vm.clearUserAddressSpace(client);
        f.state.releasePrincipalNativeMemory(client, f.free_list);
    }
    Stage4b.copy.beginSyscallCopyTracking(client);
    defer _ = Stage4b.copy.takeSyscallCopyAbsent();
    const populated = Stage4b.copy.populateUserRange(client, base, 4096, true);
    try std.testing.expectEqual(base, populated.backing_absent);
    const probed = Stage4b.copy.probeUserRange(client, base, 4096, true);
    try std.testing.expectEqual(base, probed.backing_absent);
}

test "stage4b populate partial OOM keeps successful prefix resident" {
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    try Stage4b.setup(&f);
    defer Stage4b.finish(&f);
    const ref = try Stage4b.map(&f, base, 2, false);
    var held: [127]u64 = undefined;
    for (&held) |*page| page.* = try f.free_list.popFront();
    defer for (held) |page| f.free_list.appendPage(page) catch @panic("test PMM return");
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 8192, true) == .out_of_memory);
    const resident = vm.lookupUserMappedPaddrForVa(owner, base).?;
    try std.testing.expectEqual(resident, f.state.nativeVmoPagePaddr(ref, 0).?);
    try std.testing.expectEqual(@as(?u64, null), vm.lookupUserMappedPaddrForVa(owner, base + 4096));
    try std.testing.expectEqual(@as(usize, 0), f.free_list.pageCount());
}


test "stage5 mixed cache fresh holes fault populate discard and retiring" {
    const shared = @import("state/shared_discard.zig");
    const policy = @import("memory/ram_cache_policy.zig");
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock(); defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    try Stage4b.setup(&f);
    defer Stage4b.finish(&f);
    const ref = try Stage4b.map(&f, base, 5, false);
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 4096, true) == .resident);
    const leased = f.state.nativeVmoPagePaddr(ref, 0).?;
    const slot = f.state.nativeVmoSlot(ref).?;
    slot.ram_cache_state = .cached;
    const spans = [_]policy.Span{.{ .base = leased, .bytes = 4096, .owner = 9, .mode = .wc, .pat_slot = 4 }};
    const cache_snapshot: policy.Snapshot = .{ .policy = &spans };
    Stage4b.copy.publishRamCacheSnapshot(&cache_snapshot);
    defer { Stage4b.copy.publishRamCacheSnapshot(null); slot.ram_cache_state = .wb; }
    try std.testing.expectError(error.InvalidState, f.state.resolveOrInstallNativeVmoPage(ref, 0, leased, f.free_list));
    // Neither an arbitrary address nor a formerly allocated PA is fresh.
    const recycled = (try f.state.allocPhysicalPage(f.free_list)).paddr;
    try f.free_list.appendPage(recycled);
    try std.testing.expectError(error.InvalidState, f.state.resolveOrInstallNativeVmoPage(ref, 1, recycled, f.free_list));
    try std.testing.expectError(error.InvalidState, f.state.resolveOrInstallNativeVmoPage(ref, 1, leased, f.free_list));
    try std.testing.expectError(error.InvalidState, f.state.resolveOrInstallNativeVmoPage(ref, 1, physical + 127 * 4096, f.free_list));
    try std.testing.expectError(error.InvalidState, f.state.installNativeVmoPages(ref, 1, &.{leased}, f.free_list));
    var pages: [2]u64 = undefined;
    try std.testing.expectError(error.InvalidState, f.state.nativeRamCachePages(ref, 0, &pages));
    try std.testing.expect(vm.lockAddressSpace(owner));
    const fault = Stage4b.copy.resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, owner, base + 4096, true, false);
    vm.unlockAddressSpace(owner);
    try std.testing.expect(fault != null);
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base + 8192, 4096, true) == .resident);
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base + 3 * 4096, 4096, true) == .resident);
    const ranges = [_]shared.Range{ .{ .first_page = 0, .page_count = 1 }, .{ .first_page = 1, .page_count = 3 } };
    try std.testing.expect(!try shared.discard(f.state, ref, &ranges, f.free_list));
    try std.testing.expectEqual(leased, f.state.nativeVmoPagePaddr(ref, 0).?);
    for (1..4) |i| try std.testing.expect(f.state.nativeVmoPagePaddr(ref, i) == null);
    const pending_snapshot: policy.Snapshot = .{ .pending = &spans };
    Stage4b.copy.publishRamCacheSnapshot(&pending_snapshot);
    try std.testing.expect(!try shared.discard(f.state, ref, ranges[0..1], f.free_list));
    slot.ram_cache_state = .retiring;
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 4096, true) == .invalid_address);
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base + 4 * 4096, 4096, true) == .invalid_address);
    try std.testing.expectError(error.Invalid, shared.discard(f.state, ref, &ranges, f.free_list));
    try std.testing.expect(vm.lockAddressSpace(owner));
    vm.lockSharedVmObjects();
    const plan = f.state.prepareNativeVmaFaultMapping(owner, base + 4 * 4096, true, false);
    const before = f.free_list.pageCount();
    const denied = f.state.commitFreshNativeVmaFaultMapping(owner, plan, f.free_list);
    vm.unlockSharedVmObjects(); vm.unlockAddressSpace(owner);
    try std.testing.expectError(error.Denied, denied);
    try std.testing.expectEqual(before, f.free_list.pageCount());
}

test "stage5 cached ready PT exhaustion remains ALLOC" {
    var f = try MmioRetirementFixture.start(); defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock(); defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    try Stage4b.setup(&f); defer Stage4b.finish(&f);
    const ref = try Stage4b.map(&f, base, 1, false);
    f.state.nativeVmoSlot(ref).?.ram_cache_state = .cached;
    defer f.state.nativeVmoSlot(ref).?.ram_cache_state = .wb;
    for (0..3) |_| {
        pt_fail_at = pt_alloc_calls + 1;
        try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 4096, true) == .out_of_memory);
        try std.testing.expect(f.state.nativeVmoPagePaddr(ref, 0) != null);
    }
    pt_fail_at = 0;
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 4096, true) == .resident);
}

test "stage5 another AS wins before fresh commit and WC PTE inherits winner" {
    const policy = @import("memory/ram_cache_policy.zig");
    var f = try MmioRetirementFixture.start(); defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock(); defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    try Stage4b.setup(&f);
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 4096, .{ .map_read = true, .map_write = true, .close = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    const other = kernel.processPrincipalFromIndex(1).?;
    defer { vm.clearUserAddressSpace(other); f.state.releasePrincipalNativeMemory(other, f.free_list); Stage4b.finish(&f); }
    for ([_]kernel.PrincipalId{ owner, other }) |p| _ = try f.state.mmapFdIntoProcess(owner, fd, p, base, 4096, .{ .read = true, .write = true }, .{ .shared = true }, 0);
    try std.testing.expect(vm.lockAddressSpace(owner));
    vm.lockSharedVmObjects();
    const stale = f.state.prepareNativeVmaFaultMapping(owner, base, true, false);
    vm.unlockSharedVmObjects(); vm.unlockAddressSpace(owner);
    try std.testing.expect(vm.lockAddressSpace(other));
    const winner = Stage4b.copy.resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, other, base, true, false).?;
    vm.unlockAddressSpace(other);
    const slot = f.state.nativeVmoSlot(ref).?;
    slot.ram_cache_state = .cached;
    const spans = [_]policy.Span{.{ .base = winner.paddr, .bytes = 4096, .owner = 9, .mode = .wc, .pat_slot = 4 }};
    const cache_snapshot: policy.Snapshot = .{ .policy = &spans };
    Stage4b.copy.publishRamCacheSnapshot(&cache_snapshot);
    defer { Stage4b.copy.publishRamCacheSnapshot(null); slot.ram_cache_state = .wb; }
    try std.testing.expect(vm.lockAddressSpace(owner));
    defer vm.unlockAddressSpace(owner);
    vm.lockSharedVmObjects();
    const before = f.free_list.pageCount();
    const committed = f.state.commitFreshNativeVmaFaultMapping(owner, stale, f.free_list);
    vm.unlockSharedVmObjects();
    const result = try committed;
    try std.testing.expectEqual(winner.paddr, result.paddr);
    try std.testing.expectEqual(before, f.free_list.pageCount());
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, result));
    const pt_slot = vm.ensureUserPtSlotForPd(&spaces[0], 1, 0, 0).?;
    const pt = spaces[0].ptPage(pt_slot);
    // PAT slot four is the 4KiB leaf PAT bit (bit seven), not a WB PTE.
    try std.testing.expect(pt[0] & (@as(u64, 1) << 7) != 0);
}

test "stage5 DMA resolver supplies WB hole beside live WC page" {
    const sc = @import("syscall/numbers.zig");
    var f = try MmioRetirementFixture.start(); defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock(); defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    try Stage4b.setup(&f); defer Stage4b.finish(&f);
    const ref = try Stage4b.map(&f, base, 2, false);
    try std.testing.expect(Stage4b.copy.populateUserRange(owner, base, 4096, true) == .resident);
    const slot = f.state.nativeVmoSlot(ref).?;
    slot.ram_cache_state = .cached;
    const policy = @import("memory/ram_cache_policy.zig");
    const spans = [_]policy.Span{.{ .base = f.state.nativeVmoPagePaddr(ref, 0).?, .bytes = 4096, .owner = 9, .mode = .wc, .pat_slot = 4 }};
    const cache_snapshot: policy.Snapshot = .{ .policy = &spans };
    Stage4b.copy.publishRamCacheSnapshot(&cache_snapshot);
    defer { Stage4b.copy.publishRamCacheSnapshot(null); slot.ram_cache_state = .wb; }
    const device = try f.state.createDeviceFd(owner, 0x1001, .{ .query = true, .derive_dma = true, .dma_read = true, .dma_write = true, .close = true }, .{}, 16);
    var h: @import("syscalls.zig").Hooks = undefined; h.free_list = f.free_list;
    var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rax = sc.syscall_capsule_derive_dma_buffer;
    frame.rdi = device; frame.rsi = base + 4096;
    frame.rdx = @import("kernel_abi_root").capsule_abi.dma_iova_kernel_choose;
    frame.r10 = 4096;
    const fd = @import("syscall/capsule.zig").dispatch(h, f.state, owner, &frame).?;
    try std.testing.expect(fd >= @import("kernel_abi_root").fd_abi.first_dynamic_fd);
    try std.testing.expect(f.state.nativeVmoPagePaddr(ref, 1) != null);
    try std.testing.expectEqual(f.state.nativeVmoPagePaddr(ref, 1).?, f.state.dmaBufferObjectForFd(owner, @intCast(fd), .{}).?.iova);
    try f.state.closeFdWithFreeList(owner, @intCast(fd), f.free_list);
}

test "stage5 cache writer all AS transaction waits for fault publication" {
    const k = @import("syscalls.zig").KernelLockTestSupport;
    const Worker = struct {
        entered: bool = false,
        committed: bool = false,
        fn run(c: *@This()) void {
            @import("root").setTestLockDiagnosticsCpu(1);
            k.lock(); defer k.unlock();
            @atomicStore(bool, &c.entered, true, .release);
            vm.lockAllVmTransactions(); defer vm.unlockAllVmTransactions();
            @atomicStore(bool, &c.committed, true, .release);
        }
    };
    var f = try MmioRetirementFixture.start(); defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();
    Stage4b.setup(&f) catch |err| { k.unlock(); return err; };
    const ref = Stage4b.map(&f, base, 1, false) catch |err| { k.unlock(); return err; };
    f.state.nativeVmoSlot(ref).?.ram_cache_state = .cached;
    k.unlock();
    defer {
        k.lock();
        f.state.nativeVmoSlot(ref).?.ram_cache_state = .wb;
        Stage4b.finish(&f);
        k.unlock();
    }
    try std.testing.expect(vm.lockAddressSpace(owner));
    var worker: Worker = .{};
    const thread = std.Thread.spawn(.{}, Worker.run, .{&worker}) catch |err| { vm.unlockAddressSpace(owner); return err; };
    while (!@atomicLoad(bool, &worker.entered, .acquire)) std.atomic.spinLoopHint();
    const mapping = Stage4b.copy.resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, owner, base, true, false);
    const blocked = !@atomicLoad(bool, &worker.committed, .acquire);
    const mapped = if (mapping) |m| vm.mapNativeVmaFaultPage(owner, base, m) else false;
    vm.unlockAddressSpace(owner);
    thread.join();
    try std.testing.expect(blocked and mapped);
    try std.testing.expect(@atomicLoad(bool, &worker.committed, .acquire));
}

test "stage5 cache writer K transaction waits through shared discard detach" {
    const k = @import("syscalls.zig").KernelLockTestSupport;
    const Worker = struct {
        entered: bool = false,
        committed: bool = false,
        fn run(c: *@This()) void {
            @import("root").setTestLockDiagnosticsCpu(1);
            @atomicStore(bool, &c.entered, true, .release);
            k.lock(); defer k.unlock();
            vm.lockAllVmTransactions(); defer vm.unlockAllVmTransactions();
            @atomicStore(bool, &c.committed, true, .release);
        }
    };
    var f = try MmioRetirementFixture.start(); defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    k.lock();
    Stage4b.setup(&f) catch |err| { k.unlock(); return err; };
    const ref = Stage4b.map(&f, base, 1, false) catch |err| { k.unlock(); return err; };
    const populated = Stage4b.copy.populateUserRange(owner, base, 4096, true);
    f.state.nativeVmoSlot(ref).?.ram_cache_state = .cached;
    var worker: Worker = .{};
    const thread = std.Thread.spawn(.{}, Worker.run, .{&worker}) catch |err| { k.unlock(); return err; };
    while (!@atomicLoad(bool, &worker.entered, .acquire)) std.atomic.spinLoopHint();
    const discarded = @import("state/shared_discard.zig").discard(f.state, ref, &.{.{ .first_page = 0, .page_count = 1 }}, f.free_list);
    const blocked = !@atomicLoad(bool, &worker.committed, .acquire);
    const detached = f.state.nativeVmoPagePaddr(ref, 0) == null;
    k.unlock();
    thread.join();
    defer { k.lock(); f.state.nativeVmoSlot(ref).?.ram_cache_state = .wb; Stage4b.finish(&f); k.unlock(); }
    try std.testing.expect(populated == .resident);
    try std.testing.expect(try discarded);
    try std.testing.expect(blocked and detached and @atomicLoad(bool, &worker.committed, .acquire));
}

// These exercise the production shared ownership path, not a metadata allocator
// substitute. Backing metadata uses the fixture's independent host issuer.
fn sharedResident(f: *MmioRetirementFixture, pages: usize) !kernel.NativeVmoRef {
    const fd = try f.state.createZeroOnDemandVmoFd(owner, pages * 4096, .{ .write = true, .revoke = true, .map_read = true, .map_write = true, .share = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    var paddrs: [1024]u64 = undefined;
    for (paddrs[0..pages]) |*pa| pa.* = (try f.state.allocPhysicalPage(f.free_list)).paddr;
    try f.state.installNativeVmoPages(ref, 0, paddrs[0..pages], f.free_list);
    return ref;
}

test "shared discard zero PMM free succeeds for 1024 pages and exit returns all" {
    var f = try MmioRetirementFixture.startPages(1024); defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 1024 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 1024);
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    const ref = try sharedResident(&f, 1024);
    try std.testing.expectEqual(@as(usize, 0), f.free_list.pageCount());
    try std.testing.expect(try @import("state/shared_discard.zig").discard(f.state, ref, &.{.{ .first_page = 0, .page_count = 1024 }}, f.free_list));
    try std.testing.expectEqual(@as(usize, 0), f.free_list.pageCount());
    k.unlock();
    k.reclaimDiscard();
    try std.testing.expectEqual(@as(usize, 1024), f.free_list.pageCount());
    try f.free_list.validate();
}

test "shared discard all filled drains under K and OOM uses same slot ownership" {
    var f = try MmioRetirementFixture.start(); defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 3 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 3);
    const pool = &@import("memory/shared_discard_slots.zig").global;
    f.free_list.reclaimable.shared_discard_retired = pool;
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock(); defer k.unlock();
    const ref = try sharedResident(&f, 3);
    for (0..3) |i| {
        try std.testing.expect(try @import("state/shared_discard.zig").discard(f.state, ref, &.{.{ .first_page = i, .page_count = 1 }}, f.free_list));
        try std.testing.expectEqual(@as(usize, if (i == 2) 1 else 0), f.free_list.pageCount());
    }
    // A PMM allocation at zero free must find detached slots through Registry.
    const returned = try f.free_list.popFront();
    try std.testing.expectEqual(@as(usize, 0), f.free_list.pageCount());
    _ = try f.free_list.popFront();
    try std.testing.expectEqual(@as(usize, 1), f.free_list.pageCount());
    try f.free_list.appendPage(returned);
    for (pool.slots[0..pool.active]) |*slot| {
        try std.testing.expectEqual(@as(usize, 0), slot.count);
        try std.testing.expectEqual(@import("memory/shared_discard_slots.zig").State.free, slot.state);
    }
}

test "shared discard all draining or occupied returns NOT_READY before mutation" {
    var f = try MmioRetirementFixture.start(); defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 4 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 4);
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock(); defer k.unlock();
    const ref = try sharedResident(&f, 1);
    const fd: kernel.Fd = 16;
    _ = try f.state.mmapFd(owner, fd, base, 4096, .{ .read = true }, .{ .shared = true }, 0);
    const pa = f.state.nativeVmoPagePaddr(ref, 0).?;
    try std.testing.expect(vm.mapNativeVmaFaultPage(owner, base, .{ .paddr = pa, .prot = .{ .read = true } }));
    const pool = &@import("memory/shared_discard_slots.zig").global;
    const State = @import("memory/shared_discard_slots.zig").State;
    defer for (pool.slots[0..pool.active]) |*slot| { @atomicStore(State, &slot.state, .free, .release); };
    for ([_][2]State{ .{ .draining, .draining }, .{ .occupied, .occupied }, .{ .draining, .occupied } }) |states| {
        for (pool.slots[0..pool.active], states) |*slot, state| @atomicStore(State, &slot.state, state, .release);
        const before = f.free_list.pageCount();
        try std.testing.expectEqual(@as(usize, 0), pool.reclaim());
        try std.testing.expectError(error.NotReady, @import("state/shared_discard.zig").discard(f.state, ref, &.{.{ .first_page = 0, .page_count = 1 }}, f.free_list));
        try std.testing.expectEqual(@as(?u64, pa), f.state.nativeVmoPagePaddr(ref, 0));
        try std.testing.expectEqual(@as(?u64, pa), vm.lookupUserMappedPaddrForVa(owner, base));
        try std.testing.expectEqual(before, f.free_list.pageCount());
        for (pool.slots[0..pool.active], states) |*slot, state| try std.testing.expectEqual(state, slot.state);
    }
}

test "shared discard other AS overlapping DMA pins and forced retention keep range PA" {
    var f = try MmioRetirementFixture.start(); defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 8 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 8);
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock(); defer k.unlock();
    const ref = try sharedResident(&f, 2);
    const other = kernel.processPrincipalFromIndex(1).?;
    _ = try f.state.mmapFdIntoProcess(owner, 16, other, base, 8192, .{ .read = true, .write = true }, .{ .shared = true }, 0);
    const pa = f.state.nativeVmoPagePaddr(ref, 0).?;
    const pin = try f.state.createDmaMappingFd(other, .{ .device = 0x1001, .user_va = base, .iova = pa, .size = 4096 }, .{ .close = true }, .{}, 16);
    _ = try f.state.createDmaMappingFd(other, .{ .device = 0x1002, .user_va = base, .iova = pa, .size = 4096 }, .{ .close = true }, .{}, 16);
    const ranges = [_]@import("state/shared_discard.zig").Range{ .{ .first_page = 0, .page_count = 1 }, .{ .first_page = 1, .page_count = 1 } };
    try std.testing.expect(!try @import("state/shared_discard.zig").discard(f.state, ref, &ranges, f.free_list));
    try f.state.closeFdWithFreeList(other, pin, f.free_list);
    try std.testing.expect(!try @import("state/shared_discard.zig").discard(f.state, ref, ranges[0..1], f.free_list));
    f.state.revokeOwnedPinnedUserObjectsWithFreeList(other, f.free_list);
    try std.testing.expect(!f.state.rangeOverlapsPinnedUserObject(other, base, 4096));
    try std.testing.expect(@import("iommu.zig").physicalRangeQuarantined(pa, 1));
    try std.testing.expect(!try @import("state/shared_discard.zig").discard(f.state, ref, &ranges, f.free_list));
    try std.testing.expectEqual(@as(?u64, pa), f.state.nativeVmoPagePaddr(ref, 0));
    try std.testing.expect(f.state.nativeVmoPagePaddr(ref, 1) == null);
    @import("memory/dma_retention.zig").complete(0x1002);
    try std.testing.expect(try @import("state/shared_discard.zig").discard(f.state, ref, ranges[0..1], f.free_list));
}

test "shared discard leaf prune sparse unaligned multiple ranges matches per-page oracle" {
    const backing = @import("memory/vmo_backing.zig");
    var f = try MmioRetirementFixture.start(); defer f.end();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 8 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 8);
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock(); defer k.unlock();
    const fd = try f.state.createZeroOnDemandVmoFd(owner, 1280 * 4096, .{ .write = true, .revoke = true }, .{}, 16);
    const ref = f.state.nativeVmoRefForFd(owner, fd).?;
    var issuer: @import("memory/owned_storage.zig").TestAllocator = .{}; defer issuer.deinit();
    var oracle: backing.Store = .{};
    const oracle_ref = oracle.init(98); defer std.debug.assert(oracle.clear(oracle_ref));
    const indices = [_]u32{ 1, 255, 256, 520, 768, 1025 };
    for (indices) |index| {
        const pa = (try f.state.allocPhysicalPage(f.free_list)).paddr;
        try f.state.installNativeVmoPages(ref, index, &.{pa}, f.free_list);
        try oracle.prepare(oracle_ref, index, issuer.interface());
        oracle.putLocked(index, pa);
    }
    // Busy range leaves one resident PA; successful ranges share leaf zero,
    // cross a leaf boundary and include completely absent sparse leaves.
    const slot = f.state.nativeVmoSlot(ref).?;
    const view = try f.state.createNativePageView(ref, 1);
    try f.state.installNativeVmoPageViewPages(view, 0, &.{768}, f.free_list);
    defer f.state.releaseNativeVmoWithFreeList(view, f.free_list);
    const ranges = [_]@import("state/shared_discard.zig").Range{ .{ .first_page = 1, .page_count = 1 }, .{ .first_page = 250, .page_count = 300 }, .{ .first_page = 768, .page_count = 1 }, .{ .first_page = 1020, .page_count = 10 } };
    try std.testing.expect(!try @import("state/shared_discard.zig").discard(f.state, ref, &ranges, f.free_list));
    for (indices) |index| if (index != 768) { oracle.putLocked(index, 0); };
    for (ranges, 0..) |range, r| {
        if (r == 2) continue;
        for (@as(u32, @intCast(range.first_page))..@as(u32, @intCast(range.first_page + range.page_count))) |index| oracle.pruneEmptyDeferred(oracle_ref, @intCast(index));
    }
    for (0..1280) |index| {
        try std.testing.expectEqual(oracle.getLocked(@intCast(index)), slot.page_store.getLocked(@intCast(index)));
        try std.testing.expectEqual(oracle.hasPathLocked(@intCast(index)), slot.page_store.hasPathLocked(@intCast(index)));
    }
    try std.testing.expectEqual(oracle.used, slot.page_store.used);
    backing.reclaimDeferred();
}

test "MMIO overlay VMA content resolver owned precedence offsets holes and materialize errors" {
    try @import("state/vma.zig").testNativeVmaContentResolver();
}

test "MMIO overlay G1 call-site lookup trace matches before" {
    try @import("state/vma_content_trace_test.zig").run();
}

test "G2 private zero read and EXEC install into private store" {
    for ([_]bool{ false, true }) |exec| {
        var f = try MmioRetirementFixture.start();
        defer { _ = kernel.discard_pages.global.reclaim(); f.end(); }
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        defer k.unlock();
        try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 128 * 4096 }});
        try f.free_list.seedContiguousRange(physical, 128);
        const ref = try f.state.createAnonymousVmaWithPages(owner, base, 4096, .{ .read = true, .exec = exec }, .{ .read = true, .exec = exec }, .{ .private = true, .anonymous = true }, f.free_list);
        defer f.state.releasePrincipalNativeMemory(owner, f.free_list);
        f.state.zero_physical_page_hook = sharedZeroPage;
        const original = (try f.state.allocPhysicalPage(f.free_list)).paddr;
        @memset(G2.data(original), 0x6a);
        var pages = [_]u64{original};
        try f.state.installNativeVmoPages(ref, 0, &pages, f.free_list);
        const entry = f.state.getVmaTable(owner).?.entryForVa(base).?;
        entry.private_zero_base = true;
        try std.testing.expect(f.state.nativeVmaInitialMapping(owner, base) == null);
        const plan = f.state.prepareNativeVmaFaultMapping(owner, base, false, exec);
        try std.testing.expectEqual(kernel.NativeVmaPrepareKind.allocate_zero, plan.kind);
        const mapping = try f.state.commitFreshNativeVmaFaultMapping(owner, plan, f.free_list);
        try std.testing.expect(mapping.paddr != original);
        try G2.expectPattern(mapping.paddr, 0);
        try G2.expectPattern(original, 0x6a);
        try std.testing.expectEqual(@as(?u64, mapping.paddr), f.state.entryDirtyPagePaddr(entry, base));
        try std.testing.expectEqual(@as(?u64, original), f.state.nativeVmoPagePaddr(ref, 0));
        try std.testing.expect(!mapping.prot.write);
        try std.testing.expectEqual(exec, mapping.prot.exec);
    }
}

// This fixture creates zero views only in host tests. All reads, faults,
// clones, remaps and key validations below call the production helpers.
const G2 = struct {
    f: MmioRetirementFixture,
    const copy = @import("user_copy.zig");
    const bytes = @import("memory/physical_access_test.zig");
    fn start() !@This() {
        var f = try MmioRetirementFixture.startPages(1024);
        errdefer f.end();
        const k = @import("syscalls.zig").KernelLockTestSupport;
        k.lock();
        errdefer k.unlock();
        try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 1024 * 4096 }});
        try f.free_list.seedContiguousRange(physical, 1024);
        f.state.zero_physical_page_hook = sharedZeroPage;
        return .{ .f = f };
    }
    fn end(g: *@This()) void {
        for (0..5) |i| {
            const p = kernel.processPrincipalFromIndex(i).?;
            vm.clearUserAddressSpace(p);
            g.f.state.releasePrincipalNativeMemory(p, g.f.free_list);
        }
        // Both data and metadata callbacks borrow the state's cache/free list.
        // No queue pointer may survive destruction of either fixture owner.
        _ = kernel.discard_pages.global.reclaim();
        g.f.state.drainPendingDataReturns();
        @import("memory/vmo_backing.zig").reclaimDeferred();
        @import("syscalls.zig").KernelLockTestSupport.unlock();
        g.f.end();
    }
    fn data(pa: u64) []u8 {
        return bytes.slice(u8, pa, 4096).?;
    }
    fn expectPattern(pa: u64, value: u8) !void {
        for (data(pa)) |byte| try std.testing.expectEqual(value, byte);
    }
    fn map(g: *@This(), pages: usize, prot: kernel.VmaProt, max: kernel.VmaProt) !kernel.NativeVmoRef {
        const ref = try g.f.state.createAnonymousVmaWithPages(owner, base, pages * 4096, prot, max, .{ .private = true, .anonymous = true }, g.f.free_list);
        for (0..pages) |i| {
            const pa = (try g.f.state.allocPhysicalPage(g.f.free_list)).paddr;
            @memset(data(pa), @as(u8, @intCast(0x51 + i)));
            try g.f.state.installNativeVmoPages(ref, i, &.{pa}, g.f.free_list);
        }
        return ref;
    }
    fn entry(g: *@This(), p: kernel.PrincipalId, va: u64) *kernel.VmaEntry {
        return g.f.state.getVmaTable(p).?.entryForVa(va).?;
    }
    fn zero(g: *@This(), p: kernel.PrincipalId, va: u64) !void {
        try std.testing.expect(vm.lockVmTransaction(p));
        defer vm.unlockVmTransaction(p);
        const e = g.entry(p, va);
        try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(p, e.start_va, @intCast(e.size_bytes)));
        g.f.state.releaseVmaCowResources(e, g.f.free_list);
        e.cow_table = .{};
        e.cow_page_offset = 0;
        e.private_zero_base = true;
        g.f.state.refreshVmaReferences(e);
    }
    fn fault(g: *@This(), p: kernel.PrincipalId, va: u64, write: bool, exec: bool) !kernel.NativeVmaFaultMapping {
        try std.testing.expect(vm.lockAddressSpace(p));
        defer vm.unlockAddressSpace(p);
        const strict_before = vm.test_require_fault_exclusion;
        vm.test_require_fault_exclusion = true;
        defer vm.test_require_fault_exclusion = strict_before;
        const mapping = if (write)
            copy.resolveNativeVmaCowMappingWithAddressSpaceLocked(g.f.state, g.f.free_list, p, va, true, false) orelse
                copy.resolveNativeVmaFaultMappingWithAddressSpaceLocked(g.f.state, g.f.free_list, p, va, true, false)
        else copy.resolveNativeVmaFaultMappingWithAddressSpaceLocked(g.f.state, g.f.free_list, p, va, false, exec);
        const result = mapping orelse return error.TestUnexpectedResult;
        // A real #PF has no valid PTE for this access. Repeated fixture reads
        // explicitly withdraw an earlier synthetic mapping before remapping.
        // The common retirement probe tracks two architectural ASes. Extra
        // family members exercise real A/V+stores without synthetic PTEs.
        if (kernel.processIndexFromPrincipal(p).? < 2) {
            try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(p, va, 4096));
            try vm.mapNativeVmaFaultPageResult(p, va, result);
        }
        return result;
    }
    fn clone(g: *@This(), from: kernel.PrincipalId, to: kernel.PrincipalId) !void {
        try std.testing.expect(vm.lockVmTransactionPair(from, to));
        defer vm.unlockVmTransactionPair(from, to);
        try g.f.state.cloneVmaTableForFork(from, to);
        try g.f.state.detachForkChildDirtyCowTables(to, g.f.free_list);
        g.f.state.markForkCowVmasCommitted(from);
        const source = g.entry(from, base);
        try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(from, source.start_va, @intCast(source.size_bytes)));
    }
};

test "G2 zero mixed dirty read write EXEC permissions initial and DMA" {
    var g = try G2.start(); defer g.end();
    const ref = try g.map(3, .{ .read = true, .write = true, .exec = true, .pkey = 3 }, .{ .read = true, .write = true, .exec = true, .pkey = 3 });
    try g.zero(owner, base);
    const state = g.f.state;
    try std.testing.expect(state.nativeVmaInitialMapping(owner, base) == null);
    try std.testing.expectEqual(kernel.NativeVmaDmaPinMode.cow_writable, state.nativeVmaDmaPinMode(owner, base, true).?);
    const read = try g.fault(owner, base, false, false);
    const write = try g.fault(owner, base + 4096, true, false);
    const exec = try g.fault(owner, base + 8192, false, true);
    try G2.expectPattern(read.paddr, 0);
    try G2.expectPattern(write.paddr, 0);
    try G2.expectPattern(exec.paddr, 0);
    @memset(G2.data(write.paddr), 0xb7);
    for (0..3) |i| {
        const expected: u8 = @intCast(0x51 + i);
        try G2.expectPattern(state.nativeVmoPagePaddr(ref, i).?, expected);
        const e = g.entry(owner, base);
        const dirty = state.entryDirtyPagePaddr(e, base + i * 4096).?;
        try std.testing.expect(dirty != state.nativeVmoPagePaddr(ref, i).?);
        try G2.expectPattern(dirty, if (i == 1) 0xb7 else 0);
    }
    try std.testing.expectEqual(@as(u4, 3), read.prot.pkey);
    try std.testing.expectEqual(@as(u4, 3), exec.prot.pkey);
    const old_table = g.entry(owner, base).cow_table;
    const old_offset = g.entry(owner, base).cow_page_offset;
    try state.setVmaProtRange(owner, base + 4096, 4096, .{ .pkey = 3 });
    const middle = g.entry(owner, base + 4096);
    try std.testing.expect(middle.private_zero_base);
    try std.testing.expectEqual(old_table, middle.cow_table);
    try std.testing.expectEqual(old_offset + 1, middle.cow_page_offset);
    try std.testing.expect(state.nativeVmaFaultMapping(owner, base + 4096, false, false) == null);
    try std.testing.expect(state.prepareNativeVmaFaultMapping(owner, base + 4096, true, false).kind == .denied);
    try state.setVmaProtRange(owner, base + 4096, 4096, .{ .read = true, .pkey = 3 });
    try std.testing.expect(state.nativeVmaFaultMapping(owner, base + 4096, true, false) == null);
    try std.testing.expect(state.nativeVmaDmaPinMode(owner, base + 4096, true) == null);
    try std.testing.expectEqual(kernel.NativeVmaDmaPinMode.read_only, state.nativeVmaDmaPinMode(owner, base + 4096, false).?);
    try std.testing.expectEqual(old_offset + 2, g.entry(owner, base + 8192).cow_page_offset);
    try std.testing.expect(g.entry(owner, base + 8192).private_zero_base);
    try kernel.ReferenceCheck.check(state);
}

test "G2 immutable RO zero fork retains independent private ownership" {
    var g = try G2.start(); defer g.end();
    const child = kernel.processPrincipalFromIndex(1).?;
    const ref = try g.map(2, .{ .read = true, .exec = true }, .{ .read = true, .exec = true });
    try g.zero(owner, base);
    const parent_page = try g.fault(owner, base, false, false);
    try g.clone(owner, child);
    const parent_entry = g.entry(owner, base);
    const child_entry = g.entry(child, base);
    try std.testing.expect(!parent_entry.max_prot.write and !child_entry.max_prot.write);
    try std.testing.expect(parent_entry.private_zero_base and child_entry.private_zero_base);
    try std.testing.expect(!parent_entry.flags.fork_cow and !child_entry.flags.fork_cow);
    const child_page = try g.fault(child, base, false, false);
    try std.testing.expect(parent_page.paddr != child_page.paddr);
    try G2.expectPattern(parent_page.paddr, 0);
    try G2.expectPattern(child_page.paddr, 0);
    const child_hole = try g.fault(child, base + 4096, false, true);
    try G2.expectPattern(child_hole.paddr, 0);
    try std.testing.expect(g.f.state.entryDirtyPagePaddr(parent_entry, base + 4096) == null);
    try std.testing.expectError(kernel.KernelError.InvalidState, g.f.state.setVmaProtRange(child, base, 4096, .{ .read = true, .write = true }));
    try G2.expectPattern(g.f.state.nativeVmoPagePaddr(ref, 1).?, 0x52);
    try kernel.ReferenceCheck.check(g.f.state);
}


test "G2 prepared zero splits boundaries offsets and allocator rollback" {
    var g = try G2.start(); defer g.end();
    try @import("state/vma_zero_split_test.zig").run(g.f.state, g.f.free_list);
}

test "G2 zero mremap growth visible bytes and move shrink normalization" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const original = try g.map(3, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    try g.zero(owner, base);
    const dirty = try g.fault(owner, base + 4096, true, false);
    @memset(G2.data(dirty.paddr), 0xc3);
    const target = base + 0x100000;
    try std.testing.expect(vm.lockVmTransaction(owner));
    defer vm.unlockVmTransaction(owner);
    // Ambiguous overlapping movement must reject without publishing anything.
    try std.testing.expectError(kernel.KernelError.InvalidState, state.prepareMremapWithFreeList(owner, base, 3 * 4096, 4 * 4096, base + 4096, true, true, g.f.free_list));
    try std.testing.expect(g.entry(owner, base).private_zero_base);
    var grown = try state.prepareMremapWithFreeList(owner, base, 3 * 4096, 5 * 4096, target, true, true, g.f.free_list);
    defer state.discardMremapPrepared(&grown, g.f.free_list);
    try std.testing.expect(g.entry(owner, base).private_zero_base);
    try std.testing.expect(g.entry(owner, base).vmo.index == original.index);
    try std.testing.expect(!grown.destination.private_zero_base);
    try std.testing.expect(!grown.destination.flags.fork_cow);
    try std.testing.expect(grown.destination.cow_table.isNull());
    const fresh = grown.destination.vmo;
    try std.testing.expect(state.nativeVmoSlotConst(fresh).?.backing.parent.ref.isNull());
    for (0..5) |i| {
        const pa = state.nativeVmoPagePaddr(fresh, i);
        if (i == 1) {
            try std.testing.expect(pa.? != dirty.paddr);
            try G2.expectPattern(pa.?, 0xc3);
        } else try std.testing.expect(pa == null);
    }
    try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(owner, base, 3 * 4096));
    try std.testing.expectEqual(target, state.commitMremapPrepared(&grown, g.f.free_list));
    const materialized = g.entry(owner, target);
    try std.testing.expect(!materialized.private_zero_base and !materialized.flags.fork_cow and materialized.cow_table.isNull());
    // A separate zero slice retains its baseline on relocation and shrink.
    materialized.private_zero_base = true;
    const moved = target + 0x100000;
    var move = try state.prepareMremapWithFreeList(owner, target, 5 * 4096, 3 * 4096, moved, true, true, g.f.free_list);
    defer state.discardMremapPrepared(&move, g.f.free_list);
    try std.testing.expect(move.destination.private_zero_base);
    try std.testing.expectEqual(moved, state.commitMremapPrepared(&move, g.f.free_list));
    var shrink = try state.prepareMremapWithFreeList(owner, moved, 3 * 4096, 4096, 0, false, false, g.f.free_list);
    defer state.discardMremapPrepared(&shrink, g.f.free_list);
    try std.testing.expectEqual(moved, state.commitMremapPrepared(&shrink, g.f.free_list));
    try std.testing.expect(g.entry(owner, moved).private_zero_base);
    try std.testing.expectEqual(@as(u64, 4096), g.entry(owner, moved).size_bytes);
    try kernel.ReferenceCheck.check(state);
}

test "G2 zero parent child sibling grandchild content isolation" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const child = kernel.processPrincipalFromIndex(1).?;
    const sibling = kernel.processPrincipalFromIndex(2).?;
    const grandchild = kernel.processPrincipalFromIndex(3).?;
    _ = try g.map(2, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    try g.zero(owner, base);
    const parent = try g.fault(owner, base, true, false);
    @memset(G2.data(parent.paddr), 0x91);
    try g.clone(owner, child);
    try g.clone(owner, sibling);
    try g.clone(child, grandchild);
    const people = [_]kernel.PrincipalId{ owner, child, sibling, grandchild };
    var snapshots: [4]u64 = undefined;
    for (people, 0..) |p, i| {
        snapshots[i] = (try g.fault(p, base, false, false)).paddr;
        try G2.expectPattern(snapshots[i], 0x91);
        for (snapshots[0..i]) |prior| try std.testing.expect(prior != snapshots[i]);
    }
    for (people, 0..) |p, i| {
        const mapped = try g.fault(p, base, true, false);
        @memset(G2.data(mapped.paddr), @as(u8, @intCast(0xa1 + i)));
    }
    for (people, 0..) |p, i| try G2.expectPattern((try g.fault(p, base, false, false)).paddr, @intCast(0xa1 + i));
    // Each private view may discard independently; no other table is removed.
    for (people, 0..) |p, i| {
        try g.zero(p, base);
        try G2.expectPattern((try g.fault(p, base, false, false)).paddr, 0);
        for (people[i + 1..], i + 1..) |other, j| try G2.expectPattern((try g.fault(other, base, false, false)).paddr, @intCast(0xa1 + j));
    }
    try kernel.ReferenceCheck.check(state);
}

test "G2 pager WAIT rejects zero hole and preserves queue until copyout" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const output = @import("syscall/fd.zig").PagerOutputTestSupport;
    const sc = @import("syscall/numbers.zig");
    _ = try g.map(1, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    const port_fd = try state.createPagerPortFd(owner, .{}, 16);
    const vmo_fd = try state.createPagerVmoFd(owner, 4096, .{ .close = true, .pager_attach = true }, .{}, 16);
    _ = try state.attachPagerVmo(owner, port_fd, vmo_fd, 0x6a);
    const port = state.pagerPortRefForFd(owner, port_fd, .{ .wait = true, .pager_fault = true }).?;
    // Closing the last VMO handle publishes a real queued RELEASE event.
    try state.closeFdWithFreeList(owner, vmo_fd, g.f.free_list);
    const event = state.peekPagerEvent(port).?;
    try std.testing.expect(output.resident(state, owner, base, 64));
    try g.zero(owner, base);
    try std.testing.expect(!output.resident(state, owner, base, 64));
    const Hook = struct {
        var calls: usize = 0;
        var fail_at: usize = 0;
        fn copy(_: kernel.PrincipalId, va: u64, _: []const u8) bool {
            std.debug.assert(va == base);
            calls += 1;
            return calls != fail_at;
        }
    };
    var hooks: @import("syscalls.zig").Hooks = undefined;
    hooks.copy_bytes_to_user_va = Hook.copy;
    var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rdi = port_fd;
    frame.rsi = base;
    Hook.calls = 0;
    Hook.fail_at = 0;
    try std.testing.expectEqual(sc.syscall_err_invalid, output.wait(hooks, state, owner, &frame));
    try std.testing.expectEqual(@as(usize, 0), Hook.calls);
    try std.testing.expectEqual(event, state.peekPagerEvent(port).?);
    _ = try g.fault(owner, base, true, false);
    try std.testing.expect(output.resident(state, owner, base, 64));
    for ([_]usize{ 1, 2 }) |fail| {
        Hook.calls = 0;
        Hook.fail_at = fail;
        try std.testing.expectEqual(sc.syscall_err_invalid, output.wait(hooks, state, owner, &frame));
        try std.testing.expectEqual(fail, Hook.calls);
        try std.testing.expectEqual(event, state.peekPagerEvent(port).?);
    }
    Hook.calls = 0;
    Hook.fail_at = 0;
    try std.testing.expectEqual(sc.syscall_ok, output.wait(hooks, state, owner, &frame));
    try std.testing.expectEqual(@as(usize, 2), Hook.calls);
    try std.testing.expect(state.peekPagerEvent(port) == null);
}

test "G2 futex zero resident validation preserves private identity without allocation under F" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const keys = @import("memory/futex_key.zig");
    const resolver = @import("syscall/runtime.zig").ResolverTestSupport;
    const k = @import("syscalls.zig").KernelLockTestSupport;
    const ref = try g.map(1, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    const old = state.nativeVmoPagePaddr(ref, 0).?;
    const initial = blk: {
        k.unlock(); defer k.lock();
        break :blk try resolver.resolve(state, owner, base + 4, .key_only);
    };
    try g.zero(owner, base);
    // An old WB PTE is insufficient when its retained backing is hidden.
    try vm.mapNativeVmaFaultPageResult(owner, base, .{ .paddr = old, .prot = .{ .read = true, .write = true } });
    const calls = invocation_allocator.calls;
    const pt_calls = pt_alloc_calls;
    k.unlock();
    {
        defer k.lock();
        const zero_key = try resolver.resolve(state, owner, base + 4, .key_only);
        try std.testing.expect(initial.eql(zero_key));
        try std.testing.expectError(keys.Error.BadMapping, resolver.resolve(state, owner, base + 4, .wait_read));
        try std.testing.expectError(keys.Error.BadMapping, resolver.resolve(state, owner, base + 4, .rmw_write));
    }
    try std.testing.expectEqual(calls, invocation_allocator.calls);
    try std.testing.expectEqual(pt_calls, pt_alloc_calls);
    const owned = try g.fault(owner, base, true, false);
    try std.testing.expect(owned.paddr != old);
    k.unlock();
    {
        defer k.lock();
        try std.testing.expect(initial.eql(try resolver.resolve(state, owner, base + 4, .wait_read)));
        try std.testing.expect(initial.eql(try resolver.resolve(state, owner, base + 4, .rmw_write)));
    }
    try std.testing.expectEqual(calls, invocation_allocator.calls);
    // identity does not depend on whether the private PA has been materialized.
    try g.zero(owner, base);
    k.unlock();
    {
        defer k.lock();
        try std.testing.expect(initial.eql(try resolver.resolve(state, owner, base + 4, .key_only)));
    }
}

test "G2 explicit boot construction exclusion" {
    try @import("boot/construction_boundary.zig").testBoundary();
}

test "G2 shared table read and EXEC hole snapshots dirty slice before publication" {
    for ([_]bool{ false, true }) |exec| {
        var g = try G2.start(); defer g.end();
        const state = g.f.state;
        const original = try g.map(3, .{ .read = true, .write = true, .exec = true }, .{ .read = true, .write = true, .exec = true });
        try g.zero(owner, base);
        const dirty = try g.fault(owner, base + 4096, true, false);
        @memset(G2.data(dirty.paddr), 0xd2);
        const old_table = g.entry(owner, base).cow_table;
        try state.setVmaProtRange(owner, base + 8192, 4096, .{ .read = true, .exec = true });
        try std.testing.expect(!state.nativeCowTableIsUnique(old_table));
        try std.testing.expect(!state.nativeVmaInitialMapping(owner, base + 4096).?.prot.write);
        try std.testing.expect(!state.nativeVmaFaultMapping(owner, base + 4096, false, false).?.prot.write);
        const ready = state.prepareNativeVmaFaultMapping(owner, base + 4096, false, false);
        try std.testing.expect(ready.kind == .ready and !ready.mapping.prot.write);
        try std.testing.expect(state.prepareNativeVmaCowMapping(owner, base, true, false).kind == .locked_slow_path);
        const zero = try g.fault(owner, base, false, exec);
        try G2.expectPattern(zero.paddr, 0);
        const before = g.entry(owner, base);
        const after = g.entry(owner, base + 8192);
        try std.testing.expect(!std.meta.eql(old_table, before.cow_table));
        try std.testing.expect(std.meta.eql(old_table, after.cow_table));
        try std.testing.expectEqual(@as(u32, 0), before.cow_page_offset);
        try std.testing.expectEqual(@as(u32, 2), after.cow_page_offset);
        const copied_dirty = state.entryDirtyPagePaddr(before, base + 4096).?;
        try std.testing.expect(copied_dirty != dirty.paddr);
        try G2.expectPattern(copied_dirty, 0xd2);
        try G2.expectPattern(dirty.paddr, 0xd2);
        try G2.expectPattern(state.nativeVmoPagePaddr(original, 0).?, 0x51);
        try G2.expectPattern(state.nativeVmoPagePaddr(original, 1).?, 0x52);
        try std.testing.expect(state.entryDirtyPagePaddr(after, base + 8192) == null);
        try kernel.ReferenceCheck.check(state);
    }
}

test "G2 zero source revalidation rejects old base plan" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    _ = try g.map(1, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    g.entry(owner, base).flags.fork_cow = true;
    const plan = state.prepareNativeVmaCowMapping(owner, base, true, false);
    try std.testing.expect(plan.kind == .allocate_copy and plan.source_paddr != 0);
    try std.testing.expect(state.nativeVmaCowPlanSourceIsCurrent(owner, plan));
    try g.zero(owner, base);
    try std.testing.expect(!state.nativeVmaCowPlanSourceIsCurrent(owner, plan));
    var loan = try @import("state/vmo.zig").allocatePrivateZeroLoan(state, g.f.free_list);
    defer loan.finish(false);
    try std.testing.expect(state.commitNativeVmaCowMapping(owner, plan, loan.paddr, g.f.free_list) == null);
    try std.testing.expect(g.entry(owner, base).cow_table.isNull());
}

test "G2 ordinary initial mapping cannot merge into zero baseline" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const old = try g.map(1, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    try g.zero(owner, base);
    const adjacent = try state.createAnonymousVmaWithPages(owner, base + 4096, 4096, .{ .read = true, .write = true }, .{ .read = true, .write = true }, .{ .private = true, .anonymous = true }, g.f.free_list);
    try std.testing.expect(!std.meta.eql(old, adjacent));
    try std.testing.expectEqual(@as(u64, 4096), g.entry(owner, base).size_bytes);
    try std.testing.expect(g.entry(owner, base).private_zero_base);
    const fresh = g.entry(owner, base + 4096);
    try std.testing.expect(!fresh.private_zero_base and !fresh.flags.fork_cow and fresh.cow_table.isNull());
    try std.testing.expectEqual(@as(u64, 0), fresh.vmo_offset);
    try std.testing.expectEqual(@as(u32, 0), fresh.cow_page_offset);
    try std.testing.expect(state.nativeVmaInitialMapping(owner, base + 4096) == null);
    try kernel.ReferenceCheck.check(state);
}

test "G2 strict runtime ordinary copy plan preserves A" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const ref = try g.map(3, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    const original = state.nativeVmoPagePaddr(ref, 1).?;
    g.entry(owner, base).flags.fork_cow = true;
    try std.testing.expect(!g.entry(owner, base).private_zero_base);
    const mapping = try g.fault(owner, base + 4096, true, false);
    // Legacy host physical copying is stubbed. This fixture constrains the
    // real runtime lock/plan path and PA transfer, not legacy copied bytes.
    try std.testing.expect(mapping.paddr != original);
    try std.testing.expectEqual(@as(?u64, mapping.paddr), state.entryDirtyPagePaddr(g.entry(owner, base), base + 4096));
    try std.testing.expectEqual(@as(?u64, original), state.nativeVmoPagePaddr(ref, 1));
    try kernel.ReferenceCheck.check(state);
}

test "G2 zero mremap sliced move keeps distinct VMO and COW offsets" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const ref = try state.createNativeVmo(.anonymous, 10 * 4096);
    try state.createVmaWithRetainedVmo(owner, base, 3 * 4096, .{ .read = true, .write = true }, .{ .read = true, .write = true }, .{ .private = true, .anonymous = true }, ref, 7 * 4096);
    for (7..10) |i| {
        const pa = (try state.allocPhysicalPage(g.f.free_list)).paddr;
        @memset(G2.data(pa), 0x65);
        try state.installNativeVmoPages(ref, i, &.{pa}, g.f.free_list);
    }
    try g.zero(owner, base);
    const dirty = try g.fault(owner, base + 4096, true, false);
    @memset(G2.data(dirty.paddr), 0xe6);
    const old_cow = g.entry(owner, base).cow_table;
    const target = base + 0x200000;
    try std.testing.expect(vm.lockVmTransaction(owner));
    defer vm.unlockVmTransaction(owner);
    var move = try state.prepareMremapWithFreeList(owner, base + 4096, 2 * 4096, 4096, target, true, true, g.f.free_list);
    defer state.discardMremapPrepared(&move, g.f.free_list);
    try std.testing.expectEqual(@as(u64, 8 * 4096), move.destination.vmo_offset);
    try std.testing.expectEqual(@as(u32, 1), move.destination.cow_page_offset);
    try std.testing.expect(move.destination.private_zero_base);
    try std.testing.expectEqual(old_cow, move.destination.cow_table);
    try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(owner, base + 4096, 2 * 4096));
    try std.testing.expectEqual(target, state.commitMremapPrepared(&move, g.f.free_list));
    const kept = g.entry(owner, target);
    try std.testing.expectEqual(@as(u64, 8 * 4096), kept.vmo_offset);
    try std.testing.expectEqual(@as(u32, 1), kept.cow_page_offset);
    try std.testing.expectEqual(@as(?u64, dirty.paddr), state.resolveNativeVmaContent(kept, target, .resolved).residentPaddr());
    try G2.expectPattern(dirty.paddr, 0xe6);
    try std.testing.expect(g.entry(owner, base).private_zero_base);
    try std.testing.expectEqual(@as(u64, 7 * 4096), g.entry(owner, base).vmo_offset);
    try std.testing.expectEqual(@as(u32, 0), g.entry(owner, base).cow_page_offset);
    try std.testing.expect(state.vmaEntryForVaConst(owner, base + 4096) == null);
    try kernel.ReferenceCheck.check(state);
}

test "G2 direct prepared COW winner and locked slow private ownership" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const vmo = @import("state/vmo.zig");
    const original = try g.map(4, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    try g.zero(owner, base);
    // Keep the table identity fixed across this defensive winner case. A plan
    // naming null table is correctly stale after another fault creates one.
    _ = try g.fault(owner, base + 3 * 4096, false, false);
    try std.testing.expect(vm.lockVmTransaction(owner));
    defer vm.unlockVmTransaction(owner);
    const plan = state.prepareNativeVmaCowMapping(owner, base, true, false);
    try std.testing.expect(plan.kind == .allocate_zero and plan.private_zero_base);
    var first = try vmo.allocatePrivateZeroLoan(state, g.f.free_list);
    var installed = false;
    defer first.finish(installed);
    const mapping = state.commitNativeVmaCowMapping(owner, plan, first.paddr, g.f.free_list).?;
    installed = mapping.paddr == first.paddr;
    try std.testing.expect(installed);
    try G2.expectPattern(mapping.paddr, 0);
    var loser = try vmo.allocatePrivateZeroLoan(state, g.f.free_list);
    defer loser.finish(false);
    const winner = state.commitNativeVmaCowMapping(owner, plan, loser.paddr, g.f.free_list).?;
    try std.testing.expectEqual(mapping.paddr, winner.paddr);
    try std.testing.expect(winner.paddr != loser.paddr);
    const ready = state.prepareNativeVmaCowMapping(owner, base, true, false);
    try std.testing.expect(ready.kind == .ready);
    try std.testing.expectEqual(mapping.paddr, ready.mapping.paddr);
    const slow = state.ensureNativeVmaCowMappingLockedSlow(owner, base + 4096, true, false, g.f.free_list).?;
    try G2.expectPattern(slow.paddr, 0);
    try std.testing.expectEqual(slow.paddr, state.nativeVmaInitialMapping(owner, base + 4096).?.paddr);
    const read_plan = state.prepareNativeVmaFaultMapping(owner, base + 8192, false, false);
    try std.testing.expect(read_plan.kind == .allocate_zero and read_plan.private_zero_base);
    const read = try state.commitFreshNativeVmaFaultMapping(owner, read_plan, g.f.free_list);
    try G2.expectPattern(read.paddr, 0);
    try std.testing.expectEqual(@as(?u64, read.paddr), state.entryDirtyPagePaddr(g.entry(owner, base), base + 8192));
    for (0..4) |i| try G2.expectPattern(state.nativeVmoPagePaddr(original, i).?, @intCast(0x51 + i));
    try kernel.ReferenceCheck.check(state);
}

test "G2 zero fault all prepare allocations rollback and rejected returns retain ownership" {
    var g = try G2.start(); defer g.end();
    try @import("state/vma_zero_fault_oom_test.zig").run(g.f.state, g.f.free_list);
}

test "G2 futex RMW rejects shared zero table even with writable stale PTE" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const keys = @import("memory/futex_key.zig");
    const resolver = @import("syscall/runtime.zig").ResolverTestSupport;
    const k = @import("syscalls.zig").KernelLockTestSupport;
    _ = try g.map(3, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    try g.zero(owner, base);
    const dirty = try g.fault(owner, base + 4096, true, false);
    try state.setVmaProtRange(owner, base + 8192, 4096, .{ .read = true });
    const e = g.entry(owner, base);
    try std.testing.expect(!e.flags.fork_cow and e.flags.anonymous and e.private_zero_base);
    try std.testing.expect(!state.nativeCowTableIsUnique(e.cow_table));
    try std.testing.expect(vm.lockVmTransaction(owner));
    try std.testing.expect(vm.invalidatePresentUserLinearRegionPtes(owner, base + 4096, 4096));
    try vm.mapNativeVmaFaultPageResult(owner, base + 4096, .{ .paddr = dirty.paddr, .prot = .{ .read = true, .write = true } });
    vm.unlockVmTransaction(owner);
    const allocations = invocation_allocator.calls;
    const pt_allocations = pt_alloc_calls;
    k.unlock();
    {
        defer k.lock();
        const identity = try resolver.resolve(state, owner, base + 4096 + 4, .key_only);
        try std.testing.expect(identity.eql(try resolver.resolve(state, owner, base + 4096 + 4, .wait_read)));
        try std.testing.expectError(keys.Error.BadMapping, resolver.resolve(state, owner, base + 4096 + 4, .rmw_write));
    }
    try std.testing.expectEqual(allocations, invocation_allocator.calls);
    try std.testing.expectEqual(pt_allocations, pt_alloc_calls);
}

test "G2 zero growth prepare later-copy OOM rolls back all visible state" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const vmo = @import("state/vmo.zig");
    const ref = try g.map(3, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    try g.zero(owner, base);
    var source: [3]u64 = undefined;
    for (&source, 0..) |*pa, i| {
        pa.* = (try g.fault(owner, base + i * 4096, true, false)).paddr;
        @memset(G2.data(pa.*), @as(u8, @intCast(0xb1 + i)));
    }
    _ = kernel.discard_pages.global.reclaim();
    const before = g.entry(owner, base).*;
    const refs = state.nativeVmoRefCount(ref).?;
    const free = g.f.free_list.pageCount();
    const active = state.getVmaTable(owner).?.active_count;
    defer vmo.test_private_zero_allocator = null;
    // Every currently visible page requires a pre-allocation return record.
    // Scan each reservation, including failure after earlier copied pages.
    for (1..5) |nth| {
        var issuer: kernel.InvocationStorageTestAllocator = .{};
        defer issuer.deinit();
        issuer.fail_at = nth;
        vmo.test_private_zero_allocator = issuer.interface();
        {
        try std.testing.expect(vm.lockVmTransaction(owner));
        defer vm.unlockVmTransaction(owner);
        if (state.prepareMremapWithFreeList(owner, base, 3 * 4096, 5 * 4096, base + 0x300000, true, true, g.f.free_list)) |value| {
            var prepared = value;
            defer state.discardMremapPrepared(&prepared, g.f.free_list);
            try std.testing.expectEqual(@as(usize, 4), nth);
            try std.testing.expectEqual(@as(usize, 3), issuer.calls);
        } else |err| {
            try std.testing.expectEqual(kernel.KernelError.OutOfFreePages, err);
            try std.testing.expect(nth <= 3);
            try std.testing.expectEqual(nth, issuer.calls);
        }
        }
        _ = kernel.discard_pages.global.reclaim();
        try std.testing.expectEqual(@as(usize, 0), issuer.active());
        try std.testing.expectEqual(free, g.f.free_list.pageCount());
        try std.testing.expectEqual(active, state.getVmaTable(owner).?.active_count);
        try std.testing.expectEqual(refs, state.nativeVmoRefCount(ref).?);
        try std.testing.expectEqual(before.cow_table, g.entry(owner, base).cow_table);
        try std.testing.expect(g.entry(owner, base).private_zero_base);
        try std.testing.expect(state.vmaEntryForVaConst(owner, base + 0x300000) == null);
        for (source, 0..) |pa, i| {
            try std.testing.expectEqual(@as(?u64, pa), state.resolveNativeVmaContent(g.entry(owner, base), base + i * 4096, .resolved).residentPaddr());
            try G2.expectPattern(pa, @intCast(0xb1 + i));
            try G2.expectPattern(state.nativeVmoPagePaddr(ref, i).?, @intCast(0x51 + i));
        }
        try kernel.ReferenceCheck.check(state);
    }
    std.debug.print("G2 growth loan reservations: 3 nth OOM rollbacks and control passed\n", .{});
}

test "G2 zero growth rollback keeps rejected candidate until PMM accepts" {
    var g = try G2.start(); defer g.end();
    const state = g.f.state;
    const vmo = @import("state/vmo.zig");
    _ = try g.map(3, .{ .read = true, .write = true }, .{ .read = true, .write = true });
    try g.zero(owner, base);
    var source: [3]u64 = undefined;
    for (&source, 0..) |*pa, i| {
        pa.* = (try g.fault(owner, base + i * 4096, true, false)).paddr;
        @memset(G2.data(pa.*), @as(u8, @intCast(0xc1 + i)));
    }
    _ = kernel.discard_pages.global.reclaim();
    const free = g.f.free_list.pageCount();
    const original_cow = g.entry(owner, base).cow_table;
    const Hook = struct {
        var calls: usize = 0;
        var candidate: u64 = 0;
        var hold: ?kernel.DmaRetentionTestHold = null;
        fn zero(pa: u64) bool {
            calls += 1;
            if (calls == 2) {
                candidate = pa;
                hold = kernel.DmaRetentionTestHold.init(pa, 1) catch unreachable;
                return false;
            }
            return sharedZeroPage(pa);
        }
    };
    var issuer: kernel.InvocationStorageTestAllocator = .{};
    defer issuer.deinit();
    vmo.test_private_zero_allocator = issuer.interface();
    defer vmo.test_private_zero_allocator = null;
    Hook.calls = 0;
    Hook.candidate = 0;
    Hook.hold = null;
    defer if (Hook.hold) |*hold| hold.end();
    state.zero_physical_page_hook = Hook.zero;
    defer state.zero_physical_page_hook = sharedZeroPage;
    {
        try std.testing.expect(vm.lockVmTransaction(owner));
        defer vm.unlockVmTransaction(owner);
        try std.testing.expectError(kernel.KernelError.InvalidState, state.prepareMremapWithFreeList(owner, base, 3 * 4096, 5 * 4096, base + 0x400000, true, true, g.f.free_list));
    }
    try std.testing.expectEqual(@as(usize, 2), Hook.calls);
    try std.testing.expect(Hook.candidate != 0);
    try std.testing.expectError(kernel.KernelError.PageQuarantined, g.f.free_list.validateReturnPage(Hook.candidate));
    _ = kernel.discard_pages.global.reclaim();
    try std.testing.expectEqual(free - 1, g.f.free_list.pageCount());
    try std.testing.expectEqual(@as(usize, 1), issuer.active());
    try std.testing.expectEqual(original_cow, g.entry(owner, base).cow_table);
    try std.testing.expect(state.vmaEntryForVaConst(owner, base + 0x400000) == null);
    for (source, 0..) |pa, i| try G2.expectPattern(pa, @intCast(0xc1 + i));
    Hook.hold.?.end();
    Hook.hold = null;
    _ = kernel.discard_pages.global.reclaim();
    try std.testing.expectEqual(free, g.f.free_list.pageCount());
    try std.testing.expectEqual(@as(usize, 0), issuer.active());
    try std.testing.expectEqual(@as(usize, 0), kernel.discard_pages.global.reclaim());
    try kernel.ReferenceCheck.check(state);
}

test "PROCESS_MAP records the flags pkey in prot, max_prot and PTEs on every path" {
    const abi = @import("kernel_abi_root");
    const sc = @import("syscall/numbers.zig");
    const pa = abi.process_abi;
    const v = abi.vm_abi;
    var f = try MmioRetirementFixture.start();
    defer f.end();
    const k = @import("syscalls.zig").KernelLockTestSupport;
    k.lock();
    defer k.unlock();
    try f.free_list.installRegions(&.{.{ .id = 0, .start = physical, .end = physical + 256 * 4096 }});
    try f.free_list.seedContiguousRange(physical, 128);
    // Resident pages: a shared PROCESS_MAP installs its PTEs eagerly.
    const vmo = try f.state.createAnonymousVmoFd(owner, 4 * 4096, .{ .map_read = true, .map_write = true, .map_exec = true, .share = true, .close = true }, .{}, 16);
    // Pages outside the seeded free range, so the PMM never hands them out.
    try f.state.installNativeVmoPages(f.state.nativeVmoRefForFd(owner, vmo).?, 0, &.{ physical + 200 * 4096, physical + 201 * 4096 }, null);
    const process_fd = try f.state.createProcessFd(owner, .{ .principal_raw = @intFromEnum(owner), .state = .active, .exit_code = 0 }, .{ .map_into = true, .close = true }, .{}, 16);
    var h: @import("syscalls.zig").Hooks = undefined;
    h.free_list = f.free_list;
    h.copy_user_bytes_from_va = copyIteratorBatch;
    const key: u64 = 5;
    const key_bits = key << pa.process_map_pkey_shift;
    const Map = struct {
        fn call(hh: anytype, st: *kernel.KernelState, fd: u64, vmo_fd: u64, va: u64, prot: u64, flags: u64) u64 {
            var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
            frame.rax = sc.syscall_process_map;
            frame.rdi = fd; frame.rsi = vmo_fd; frame.rdx = va;
            frame.r10 = 4096; frame.r8 = prot; frame.r9 = flags;
            return @import("syscall/process.zig").dispatch(hh, st, owner, &frame).?;
        }
    };
    const fd_private = base;
    const fd_shared = base + (1 << 21);
    const anon = base + (2 << 21);
    const replaced = base + (3 << 21);
    try std.testing.expectEqual(fd_private, Map.call(h, f.state, process_fd, vmo, fd_private, v.prot_read | v.prot_exec, pa.process_map_flag_private | key_bits));
    try std.testing.expectEqual(fd_shared, Map.call(h, f.state, process_fd, vmo, fd_shared, v.prot_read, pa.process_map_flag_shared | key_bits));
    try std.testing.expectEqual(anon, Map.call(h, f.state, process_fd, 0, anon, v.prot_read | v.prot_write, pa.process_map_flag_private | pa.process_map_flag_anonymous | key_bits));
    // REPLACE, anonymous and FD: the replacement carries its own key.
    try std.testing.expectEqual(replaced, Map.call(h, f.state, process_fd, 0, replaced, 0, pa.process_map_flag_private | pa.process_map_flag_anonymous));
    try std.testing.expectEqual(replaced, Map.call(h, f.state, process_fd, 0, replaced, v.prot_read, pa.process_map_flag_private | pa.process_map_flag_anonymous | pa.process_map_flag_replace | key_bits));
    try std.testing.expectEqual(fd_private, Map.call(h, f.state, process_fd, vmo, fd_private, v.prot_read, pa.process_map_flag_private | pa.process_map_flag_replace | (@as(u64, 6) << pa.process_map_pkey_shift)));
    // Bits 4..7 stay unknown.
    for (4..8) |bit| try std.testing.expectEqual(sc.syscall_err_invalid, Map.call(h, f.state, process_fd, vmo, base + (4 << 21), v.prot_read, pa.process_map_flag_private | (@as(u64, 1) << @intCast(bit))));
    // Batch: a keyed and an unkeyed entry each keep their own key.
    iterator_batch_entries = .{
        .{ vmo, base + (5 << 21), 4096, v.prot_read, 0, pa.process_map_flag_shared | key_bits },
        .{ vmo, base + (6 << 21), 4096, v.prot_read, 4096, pa.process_map_flag_shared },
    };
    var frame = std.mem.zeroes(@import("interrupts.zig").TrapFrame);
    frame.rax = sc.syscall_process_map_batch; frame.rdi = process_fd; frame.rsi = 0x1000; frame.rdx = 2;
    try std.testing.expectEqual(sc.syscall_ok, @import("syscall/process.zig").dispatch(h, f.state, owner, &frame).?);
    const expected = [_][2]u64{ .{ fd_private, 6 }, .{ fd_shared, key }, .{ anon, key }, .{ replaced, key }, .{ base + (5 << 21), key }, .{ base + (6 << 21), 0 } };
    for (expected) |pair| {
        const entry = f.state.vmaEntryForVaConst(owner, pair[0]).?;
        try std.testing.expectEqual(@as(u4, @intCast(pair[1])), entry.prot.pkey);
        try std.testing.expectEqual(@as(u4, @intCast(pair[1])), entry.max_prot.pkey);
        if (vm.PresentLeafTestSupport.entry(owner, pair[0]) == null) {
            const mapping = @import("user_copy.zig").resolveNativeVmaFaultMappingWithAddressSpaceLocked(f.state, f.free_list, owner, pair[0], false, false).?;
            try std.testing.expect(vm.mapNativeVmaFaultPage(owner, pair[0], mapping));
        }
        const leaf = vm.PresentLeafTestSupport.entry(owner, pair[0]).?;
        try std.testing.expectEqual(pair[1], (leaf >> vm.PresentLeafTestSupport.pkey_shift) & 0xF);
    }
    // MPROTECT changes permissions, never the key.
    try std.testing.expectEqual(sc.syscall_ok, try f.syscall(sc.syscall_mprotect, .{ anon, 4096, v.prot_read, 0, 0, 0 }));
    try std.testing.expectEqual(@as(u4, @intCast(key)), f.state.vmaEntryForVaConst(owner, anon).?.prot.pkey);
    vm.clearUserAddressSpace(owner);
    f.state.releasePrincipalNativeMemory(owner, f.free_list);
}
