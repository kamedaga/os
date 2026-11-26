const std = @import("std");
const kernel = @import("kernel.zig");
const types = @import("state/types.zig");
const vm = @import("memory/user_vm.zig");
const keys = @import("memory/futex_key.zig");
const vmo = @import("state/vmo.zig");
const refs = @import("state/reference_check.zig");
const sys = @import("syscalls.zig");
const slots = @import("memory/slot_table.zig");
const expect = std.testing.expect;
var spaces: [2]vm.UserAddressSpace align(4096) = .{ .{}, .{} };
var directory: vm.UserAddressSpaceTable = .{};
const base: u64 = 0x400000;
fn flush(_: kernel.PrincipalId, _: u64) void {}
fn flushRange(_: kernel.PrincipalId, _: u64, _: usize) void {}
var translate_count: usize = 0;
var fail_translate: ?usize = null;
var invalid_translate = false;
fn translate(p: @import("memory/addresses.zig").KernelVirtualAddress) ?@import("memory/addresses.zig").PhysicalAddress {
    translate_count += 1;
    if (fail_translate == translate_count) return if (invalid_translate) .fromInt(1 << 52) else null;
    return .fromInt(p.toInt());
}
fn seed(_: []u64) void {}
const Fixture = struct {
    state: *kernel.KernelState,
    owners: [2]kernel.PrincipalId,
    fn init() !Fixture {
        comptime std.debug.assert(@import("builtin").is_test);
        const state = try std.testing.allocator.create(kernel.KernelState);
        state.* = .{};
        spaces = .{ .{}, .{} };
        directory = .{};
        directory.initializeFreshStorage(&spaces);
        vm.init(.{ .pt_allocator = ExecAllocator.allocator(), .user_spaces = &directory, .four_gib = 1 << 32, .physical_map_limit = 1 << 52, .user_low_va = 4096, .user_top_va = 1 << 47, .dynamic_map_base_va = base, .dynamic_map_end_va = 1 << 46, .user_va = base, .user_stack_page_va = base + 4096, .canonical_user_limit_exclusive = 1 << 47, .page_entries = 512, .page_addr_mask = 0x000f_ffff_ffff_f000, .page_present = 1, .page_rw = 2, .page_user = 4, .page_ps = 128, .page_nx = @as(u64, 1) << 63, .flush_user_tlb_for_principal_va = flush, .flush_user_tlb_for_principal_range = flushRange, .kernel_pointer_paddr = translate, .seed_user_pml4_with_kernel = seed });
        sys.lockKernelStateForBoot();
        const owners: [2]kernel.PrincipalId = .{ state.createProcessDescriptor("futex-a").?, state.createProcessDescriptor("futex-b").? };
        return .{ .state = state, .owners = owners };
    }
    fn end(f: *Fixture) void {
        for (0..2) |i| {
            f.state.releaseVmaTableForProcessIndex(i);
            spaces[i].pt_store.freeDetached();
            spaces[i].pd_store.freeDetached();
            spaces[i].pdp_store.freeDetached();
        }
        // Every fixture owns its unpublished retains explicitly. Tests must
        // drop those before deinit rather than erase the anchor graph here.
        f.state.deinitPools();
        sys.unlockKernelStateForBoot();
        std.testing.allocator.destroy(f.state);
    }
    fn anon(f: *Fixture, pages: u64) !types.NativeVmoRef {
        const ref = try f.state.createNativeVmo(.anonymous, pages * 4096);
        try f.state.retainNativeVmo(ref);
        return ref;
    }
    fn map(f: *Fixture, owner: usize, va: u64, ref: types.NativeVmoRef, offset: u64, private: bool) !void {
        try f.state.createVmaWithRetainedVmo(f.owners[owner], va, 4096, .{ .read = true, .write = true }, .{ .read = true, .write = true }, .{ .shared = !private, .private = private }, ref, offset);
    }
    fn key(f: *Fixture, owner: usize, va: u64, access: keys.Access) !keys.FutexKey {
        // Real K-free F -> A -> V, matching the production S3 lock boundary.
        sys.unlockKernelStateForBoot();
        defer sys.lockKernelStateForBoot();
        return @import("syscall/runtime.zig").ResolverTestSupport.resolve(f.state, f.owners[owner], va, access);
    }
};

pub fn aliases() !void {
    var f = try Fixture.init();
    defer f.end();
    vm.lockSharedVmObjects();
    const parent = try f.anon(8);
    defer f.state.releaseNativeVmo(parent);
    const anchor = try f.state.createNativeIdentity();
    defer f.state.releaseNativeVmo(anchor);
    const other = try f.state.createNativeIdentity();
    defer f.state.releaseNativeVmo(other);
    const a = try f.state.createNativeBoundPageView(parent, 2, .{ .anchor = anchor, .origin_bytes = 4096 });
    defer f.state.releaseNativeVmo(a);
    const b = try f.state.createNativeBoundPageView(parent, 1, .{ .anchor = anchor, .origin_bytes = 8192 });
    defer f.state.releaseNativeVmo(b);
    const c = try f.state.createNativeBoundPageView(parent, 1, .{ .anchor = other, .origin_bytes = 8192 });
    defer f.state.releaseNativeVmo(c);
    const unbound = try f.state.createNativeBoundPageView(parent, 1, null);
    defer f.state.releaseNativeVmo(unbound);
    try f.state.installNativeVmoPages(parent, 0, &.{ 0x100000, 0x200000, 0x300000, 0x400000 }, null);
    try f.state.installNativeVmoPageViewPages(a, 0, &.{ 3, 2 }, null);
    try f.state.installNativeVmoPageViewPages(b, 0, &.{1}, null);
    try f.map(0, base, a, 4096, false);
    try f.map(1, base + 4096, b, 0, false);
    try f.map(0, base + 8192, c, 0, false);
    try f.map(0, base + 12288, unbound, 0, false);
    try f.map(0, base + 20480, a, 0, false);
    try f.map(1, base + 16384, a, 4096, false); // fork-equivalent retained VMO
    vm.unlockSharedVmObjects();
    const ka = try f.key(0, base + 12, .key_only);
    try expect(ka.eql(try f.key(1, base + 4096 + 12, .key_only)));
    try expect(ka.eql(try f.key(1, base + 16384 + 12, .key_only)));
    try expect(!ka.eql(try f.key(0, base + 16, .key_only)));
    try expect(!ka.eql(try f.key(0, base + 8192 + 12, .key_only)));
    try expectEqual(@as(u64, 8204), ka.shared.offset_bytes);
    try expectEqual(anchor.index, ka.shared.vmo_index);
    try expectEqual(anchor.generation, ka.shared.generation);
    try expect(!ka.eql(try f.key(0, base + 20480 + 12, .key_only)));
    try expectEqual(unbound.index, (try f.key(0, base + 12288, .key_only)).shared.vmo_index);
    // Same physical PFN/RAM pool does not imply logical offset or identity.
    try expect(ka.shared.offset_bytes != 2 * 4096 + 12 + 4096);
    try refs.check(f.state);
    try expectEqual(@as(u32, 3), f.state.nativeVmoRefCount(anchor).?);
}
const expectEqual = std.testing.expectEqual;

pub fn privateAndBounds() !void {
    var f = try Fixture.init();
    defer f.end();
    const ram = try f.anon(2);
    defer f.state.releaseNativeVmo(ram);
    try f.map(0, base, ram, 0, false);
    try f.map(1, base + 4096, ram, 0, false);
    try expect((try f.key(0, base, .key_only)).eql(try f.key(1, base + 4096, .key_only)));
    try f.map(0, base + 8192, ram, 0, true);
    try f.map(1, base + 8192, ram, 0, true);
    const private = try f.key(0, base + 8192, .key_only);
    try expectEqual(f.owners[0], private.private.principal);
    try expectEqual(base + 8192, private.private.va);
    try expect(!private.eql(try f.key(1, base + 8192, .key_only)));
    const entry = @constCast(f.state.vmaEntryForVaConst(f.owners[0], base + 8192).?);
    entry.flags.fork_cow = true;
    try expect(private.eql(try f.key(0, base + 8192, .key_only)));
    try std.testing.expectError(error.InvalidAddress, f.key(0, 0, .key_only));
    try std.testing.expectError(error.InvalidAddress, f.key(0, base + 1, .key_only));
    try std.testing.expectError(error.InvalidAddress, f.key(0, std.math.maxInt(u64) - 3, .key_only));
    try std.testing.expectError(error.BadMapping, f.key(0, base + 4096, .key_only));
    entry.size_bytes = 2;
    try std.testing.expectError(error.BadMapping, f.key(0, base + 8192, .key_only));
    entry.size_bytes = 4096;
    entry.vmo_offset = std.math.maxInt(u64) - 1;
    try std.testing.expectError(error.BadMapping, f.key(0, base + 8192 + 4, .key_only));
    entry.vmo_offset = 0;
    entry.prot = .{};
    try std.testing.expectError(error.BadMapping, f.key(0, base + 8192, .key_only));
}

pub fn permissions() !void {
    var f = try Fixture.init();
    defer f.end();
    const ram = try f.anon(1);
    defer f.state.releaseNativeVmo(ram);
    try f.state.installNativeVmoPages(ram, 0, &.{0x100000}, null);
    try f.map(0, base, ram, 0, false);
    const entry = @constCast(f.state.vmaEntryForVaConst(f.owners[0], base).?);
    entry.prot.write = false;
    spaces[0].cr3 = 0x1000;
    const pt = vm.ensureUserPtSlotForPd(&spaces[0], 0, 0, 2).?;
    vm.PlacementTestSupport.writePte(&spaces[0], pt, 0, 0x100000 | 5);
    const key = try f.key(0, base, .key_only);
    try expect(key.eql(try f.key(0, base, .wait_read)));
    try std.testing.expectError(error.BadMapping, f.key(0, base, .rmw_write));
    const copy = @import("user_copy.zig");
    const policy = @import("memory/ram_cache_policy.zig");
    const saved = @atomicLoad(?*const policy.Snapshot, &@import("memory/ram_cache_snapshot.zig").current, .acquire);
    const wc = [_]policy.Span{.{ .base = 0x100000, .bytes = 4096, .owner = 1, .mode = .wc, .pat_slot = 4 }};
    const snapshot: policy.Snapshot = .{ .policy = &wc };
    copy.publishRamCacheSnapshot(&snapshot);
    try expect(key.eql(try f.key(0, base, .key_only)));
    try std.testing.expectError(error.BadMapping, f.key(0, base, .wait_read));
    copy.publishRamCacheSnapshot(saved);
    const slot = f.state.nativeVmoSlot(ram).?;
    slot.kind = .device_memory;
    try std.testing.expectError(error.BadMapping, f.key(0, base, .key_only));
    slot.kind = .anonymous;
    // EOF sparse hole remains keyable, but cannot become a new WAIT/RMW.
    const view = try f.state.createNativeBoundPageView(ram, 1, null);
    defer f.state.releaseNativeVmo(view);
    const vs = f.state.nativeVmoSlot(view).?;
    vs.page_view_sparse = true;
    try f.state.installNativeVmoPageViewPages(view, 0, &.{std.math.maxInt(u64)}, null);
    try f.map(0, base + 8192, view, 0, false);
    _ = try f.key(0, base + 8192, .key_only);
    try std.testing.expectError(error.BadMapping, f.key(0, base + 8192, .wait_read));
    // A forged self-view of a device is denied even without a binding.
    slot.kind = .device_memory;
    try std.testing.expectError(error.BadMapping, f.key(0, base + 8192, .key_only));
    slot.kind = .anonymous;
    entry.prot = .{};
    try std.testing.expectError(error.BadMapping, f.key(0, base, .key_only));
}

pub fn bindingLifetime() !void {
    var f = try Fixture.init();
    defer f.end();
    const ram = try f.anon(1);
    defer f.state.releaseNativeVmo(ram);
    const anchor = try f.state.createNativeIdentity();
    const other = try f.state.createNativeIdentity();
    defer f.state.releaseNativeVmo(other);
    const baseline = f.state.nativeVmoRefCount(anchor).?;
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.createNativeBoundPageView(ram, 1, .{ .anchor = ram, .origin_bytes = 0 }));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.createNativeBoundPageView(ram, 1, .{ .anchor = anchor, .origin_bytes = 1 }));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.createNativeBoundPageView(ram, 1, .{ .anchor = anchor, .origin_bytes = 0xfffffffffffff000 }));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.createNativeBoundPageView(.{}, 1, .{ .anchor = anchor, .origin_bytes = 0 }));
    try expectEqual(baseline, f.state.nativeVmoRefCount(anchor).?);
    const origin = 0xffffffffffffe000;
    const view = try f.state.createNativeBoundPageView(ram, 1, .{ .anchor = anchor, .origin_bytes = origin });
    const staged = try f.state.createNativeBoundPageView(ram, 1, .{ .anchor = other, .origin_bytes = 0 });
    try f.map(0, base, view, 0, false);
    const before = try f.key(0, base + 4092, .key_only);
    try expectEqual(@as(u64, origin + 4092), before.shared.offset_bytes);
    const Invalidator = struct {
        fail: bool = false,
        pub fn invalidate(i: @This(), _: kernel.PrincipalId, _: u64, _: u64) bool {
            return !i.fail;
        }
    };
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.refreshNativePageView(view, staged, Invalidator{ .fail = true }));
    try expect(before.eql(try f.key(0, base + 4092, .key_only)));
    try f.state.refreshNativePageView(view, staged, Invalidator{});
    try expect(before.eql(try f.key(0, base + 4092, .key_only)));
    // Corrupt only unpublished metadata to exercise resolver checked origin
    // arithmetic independently from creation's stronger range rejection.
    const vs = f.state.nativeVmoSlot(view).?;
    vs.logical_origin = std.math.maxInt(u64) - 3;
    try std.testing.expectError(error.BadMapping, f.key(0, base + 4, .key_only));
    vs.logical_origin = origin;
    try refs.check(f.state);
    f.state.releaseNativeVmo(anchor); // view must now be the sole owner
    try expectEqual(@as(u32, 1), f.state.nativeVmoRefCount(anchor).?);
    f.state.releaseVmaTableForProcessIndex(0);
    f.state.releaseNativeVmo(view);
    f.state.releaseNativeVmo(staged);
    try expect(f.state.nativeVmoSlot(anchor) == null);
    var reused: [64]types.NativeVmoRef = undefined;
    var count: usize = 0;
    defer for (reused[0..count]) |ref| f.state.releaseNativeVmo(ref);
    var fresh: types.NativeVmoRef = .{};
    while (count < reused.len) {
        fresh = try f.state.createNativeIdentity();
        reused[count] = fresh;
        count += 1;
        if (fresh.index == anchor.index) break;
    }
    try expectEqual(anchor.index, fresh.index);
    try expect(anchor.generation != fresh.generation);
    const new_key: keys.FutexKey = .{ .shared = .{ .vmo_index = fresh.index, .generation = fresh.generation, .offset_bytes = before.shared.offset_bytes } };
    try expect(!before.eql(new_key));
    try refs.check(f.state);
}

pub fn identityRights() !void {
    var f = try Fixture.init();
    defer f.end();
    const owner = f.owners[0];
    for ([_]types.FdRights{ .{ .read = true }, .{ .write = true }, .{ .resize = true }, .{ .map_read = true }, .{ .revoke = true } }) |rights|
        try std.testing.expectError(kernel.KernelError.InvalidState, f.state.createIdentityVmoFd(owner, rights, .{}, 16));
    const fd = try f.state.createIdentityVmoFd(owner, .{}, .{}, 16);
    const anchor = f.state.nativeVmoRefForFd(owner, fd).?;
    try expectEqual(vmo.identity_rights, f.state.fdEntryConst(owner, fd).?.rights);
    const duplicate = try f.state.dupFd(owner, fd, 16, vmo.identity_rights, .{});
    const transferred = try f.state.transferFd(owner, f.owners[1], duplicate, 16, vmo.identity_rights, .{}, .move);
    const transferred_binding = try f.state.logicalBindingForFd(f.owners[1], transferred, 4096);
    try expectEqual(anchor, transferred_binding.anchor);
    const parent = try f.anon(1);
    const bound = try f.state.createNativeBoundPageView(parent, 1, transferred_binding);
    try expectEqual(anchor, f.state.nativeVmoSlot(bound).?.logical_anchor);
    f.state.releaseNativeVmo(bound);
    f.state.releaseNativeVmo(parent);
    const attenuated = try f.state.dupFd(owner, fd, 16, .{ .inspect = true, .close = true, .transfer = true }, .{});
    const weak_transfer = try f.state.transferFd(owner, f.owners[1], attenuated, 16, .{ .inspect = true, .close = true }, .{}, .copy);
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.logicalBindingForFd(f.owners[1], weak_transfer, 0));
    try f.state.closeFd(f.owners[1], weak_transfer);
    try f.state.closeFd(owner, attenuated);
    try f.state.closeFd(f.owners[1], transferred);
    const b = try f.state.logicalBindingForFd(owner, fd, 0);
    try expectEqual(anchor, b.anchor);
    const weak = try f.state.createIdentityVmoFd(owner, .{ .inspect = true, .close = true }, .{}, 16);
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.logicalBindingForFd(owner, weak, 0));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.logicalBindingForFd(owner, 99999, 0));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.map(0, base, anchor, 0, false));
    var empty: [0]u8 = .{};
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.readFdVmoBytes(owner, fd, &empty));
    var bytes: [4]u8 = undefined;
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.readFdVmoBytes(owner, fd, &bytes));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.installNativeVmoPages(anchor, 0, &.{0x100000}, null));
    var free: types.FreePageList = .{};
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.growVmoFdWithPages(owner, fd, 4096, &free));
    try std.testing.expectError(kernel.KernelError.InvalidState, vmo.ensureNativeVmoPageStore(f.state.nativeVmoSlot(anchor).?));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.resolveOrInstallNativeVmoPage(anchor, 0, 0x100000, null));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.installNativeVmoPageViewPages(anchor, 0, &.{0}, null));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.publishPagerPages(anchor, 0, &.{0x100000}, &free));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.createNativePageView(anchor, 1));
    try std.testing.expectError(kernel.KernelError.InvalidState, f.state.publishNativeVmoParent(anchor, anchor, 0));
    try expect(f.state.nativeVmoResolvedPagePaddrOrZero(anchor, 0) == null);
    try refs.check(f.state);
    try f.state.closeFd(owner, weak);
    try f.state.closeFd(owner, fd);
    try expect(f.state.nativeVmoSlot(anchor) == null);
}

pub fn rollbackCensus() !void {
    var f = try Fixture.init();
    defer f.end();
    const ram = try f.anon(1);
    defer f.state.releaseNativeVmo(ram);
    const anchor = try f.state.createNativeIdentity();
    defer f.state.releaseNativeVmo(anchor);
    const warm = try f.state.createNativeBoundPageView(ram, 1, .{ .anchor = anchor, .origin_bytes = 0 });
    f.state.releaseNativeVmo(warm);
    var free: types.FreePageList = .{};
    const baseline = refs.census(f.state, &free);
    const as = f.state.nativeVmoSlot(anchor).?;
    const count = as.ref_count;
    as.ref_count = std.math.maxInt(u32);
    const result = f.state.createNativeBoundPageView(ram, 1, .{ .anchor = anchor, .origin_bytes = 0 });
    as.ref_count = count;
    try std.testing.expectError(kernel.KernelError.TableFull, result);
    try refs.check(f.state);
    try expectEqual(baseline, refs.census(f.state, &free));
    // A failed FD publication after identity creation owns no residual edge.
    const before = refs.census(f.state, &free);
    try std.testing.expectError(kernel.KernelError.TableFull, f.state.createIdentityVmoFd(f.owners[0], .{}, .{}, std.math.maxInt(types.Fd)));
    const after = refs.census(f.state, &free);
    try expectEqual(before.vmos, after.vmos);
    try expectEqual(before.objects, after.objects);
    try expectEqual(before.temporary, after.temporary);
}

pub fn borrowRetirement() !void {
    try borrowRetirementCase(false);
    try borrowRetirementCase(true);
}
fn borrowRetirementCase(dynamic: bool) !void {
    var f = try Fixture.init();
    defer f.end();
    const Backing = struct { var bytes: [8 * 1024 * 1024]u8 align(4096) = undefined; };
    var pages: types.FreePageList = .{};
    var space = &spaces[0];
    const index: usize = if (dynamic) types.process_count else 0;
    defer if (dynamic) f.state.releaseVmaTableForProcessIndex(index);
    if (dynamic) {
        const memory = Backing.bytes[0..];
        try pages.installRegions(&.{.{ .id = 94, .start = @intFromPtr(memory.ptr), .end = @intFromPtr(memory.ptr) + memory.len }});
        try pages.seedContiguousRange(@intFromPtr(memory.ptr), memory.len / 4096);
        try expect(f.state.ensureProcessCapacity(index + 1, &pages));
        for (2..index + 1) |_| f.owners[0] = f.state.createProcessDescriptor("futex-dynamic").?;
        space = directory.ensureSlot(index, &pages).?;
        const before = space;
        try expect(directory.ensureCapacity(513, &pages));
        try expectEqual(before, directory.get(index).?);
        // Additional VMA bodies are canonical allocations too. Growth must
        // publish pointers to old bodies, never copies of their contents.
        const extra = types.process_count;
        try expect(f.state.ensureProcessCapacity(extra + 1, &pages));
        const body = f.state.vmaTableForProcessIndex(extra).?;
        try expect(f.state.ensureProcessCapacity(f.state.process_capacity + 1, &pages));
        try expectEqual(body, f.state.vmaTableForProcessIndex(extra).?);
    }
    const ram = try f.anon(1);
    defer f.state.releaseNativeVmo(ram);
    try f.map(0, base, ram, 0, false);
    // The lifecycle writer holds K+A; the reader must borrow before waiting
    // for A. Observing the real loan counter under AD is the barrier, so this
    // test cannot pass by retiring an AS without the writer exclusion.
    try expect(vm.lockAddressSpace(f.owners[0]));
    try expectEqual(@as(usize, 1), space.borrowers);
    const body = f.state.getVmaTableConst(f.owners[0]).?;
    const Worker = struct {
        fn run(state: *kernel.KernelState, owner: kernel.PrincipalId, rejected: *bool) void {
            if (comptime @import("sync/lock_diagnostics.zig").enabled) @import("root").setTestLockDiagnosticsCpu(1);
            const result = keys.resolve(state, owner, base, false, .key_only);
            rejected.* = if (result) |_| false else |err| err == error.BadMapping;
        }
    };
    var rejected = false;
    const thread = try std.Thread.spawn(.{}, Worker.run, .{f.state, f.owners[0], &rejected});
    while (true) {
        const ready = directory.testBorrowerCount(index) == 2;
        if (ready) break;
        std.atomic.spinLoopHint();
    }
    if (dynamic) {
        try expect(directory.ensureCapacity(1025, &pages));
        try expect(f.state.ensureProcessCapacity(f.state.process_capacity + 1, &pages));
        try expectEqual(space, directory.get(index).?);
        try expectEqual(body, f.state.getVmaTableConst(f.owners[0]).?);
    }
    directory.retire(index);
    try expect(!directory.loansEnded(space));
    const key = try keys.resolveLocked(f.state, f.owners[0], base, false, .key_only);
    try expectEqual(ram.index, key.shared.vmo_index);
    try expectEqual(body, f.state.getVmaTableConst(f.owners[0]).?);
    vm.unlockAddressSpace(f.owners[0]);
    thread.join();
    try expect(rejected);
    try expect(directory.loansEnded(space));
    try expect(!vm.lockAddressSpace(f.owners[0]));
    directory.reclaimRetiredBody(space);
}

pub fn generationExhaustion() !void {
    var f = try Fixture.init();
    defer f.end();
    const ref = try f.state.createNativeIdentity();
    f.state.native_vmos.testSaturateGeneration(ref.index);
    const saturated: types.NativeVmoRef = .{ .index = ref.index, .generation = std.math.maxInt(u32) };
    f.state.releaseNativeVmo(saturated);
    try expect(f.state.native_vmos.isExhausted(ref.index));
    try std.testing.expectError(error.IndexExhausted, f.state.native_vmos.prepareIndex(ref.index, slots.hostTestAllocator()));
    const next = try f.state.createNativeIdentity();
    defer f.state.releaseNativeVmo(next);
    try expect(next.index != ref.index);
    try expect(f.state.nativeVmoSlot(ref) == null);
    try expect(f.state.nativeVmoSlot(saturated) == null);
}

pub fn dirtyCowResident() !void {
    var f = try Fixture.init();
    defer f.end();
    const ram = try f.anon(1);
    defer f.state.releaseNativeVmo(ram);
    f.state.nativeVmoSlot(ram).?.zero_on_demand = true;
    try f.map(0, base, ram, 0, true);
    @constCast(f.state.vmaEntryForVaConst(f.owners[0], base).?).flags.anonymous = true;
    try f.state.cloneVmaTableForFork(f.owners[0], f.owners[1]);
    f.state.markForkCowVmasCommitted(f.owners[0]);
    spaces[1].cr3 = 0x2000;
    const pt = vm.ensureUserPtSlotForPd(&spaces[1], 0, 0, 2).?;
    vm.PlacementTestSupport.writePte(&spaces[1], pt, 0, 0x200000 | 7);
    try std.testing.expectError(error.BadMapping, f.key(1, base, .wait_read));
    var free: types.FreePageList = .{};
    const plan = f.state.prepareNativeVmaCowMapping(f.owners[1], base, true, false);
    try expectEqual(.allocate_zero, plan.kind);
    const mapping = f.state.commitNativeVmaCowMapping(f.owners[1], plan, 0x200000, &free).?;
    try expectEqual(@as(u64, 0x200000), mapping.paddr);
    const key = try f.key(1, base, .wait_read);
    try expectEqual(f.owners[1], key.private.principal);
    try expect(key.eql(try f.key(1, base, .rmw_write)));
    spaces[1].ptPage(pt)[0] |= 1 << 7;
    try std.testing.expectError(error.BadMapping, f.key(1, base, .wait_read));
    spaces[1].ptPage(pt)[0] &= ~@as(u64, 1 << 7);
    spaces[1].ptPage(pt)[0] = 0x300000 | 7;
    try std.testing.expectError(error.BadMapping, f.key(1, base, .wait_read));
    spaces[1].ptPage(pt)[0] = 0x200000 | 5;
    try std.testing.expectError(error.BadMapping, f.key(1, base, .rmw_write));
    try expect(key.eql(try f.key(1, base, .wait_read)));
    try refs.check(f.state);
}

 pub fn sharedToPrivateResident() !void {
    var f = try Fixture.init();
    defer f.end();
    const ram = try f.anon(1);
    defer f.state.releaseNativeVmo(ram);
    try f.state.installNativeVmoPages(ram, 0, &.{0x100000}, null);
    try f.map(0, base, ram, 0, false);
    spaces[0].cr3 = 0x1000;
    const pt = vm.ensureUserPtSlotForPd(&spaces[0], 0, 0, 2).?;
    vm.PlacementTestSupport.writePte(&spaces[0], pt, 0, 0x100000 | 7);
    try expect((try f.key(0, base, .rmw_write)) == .shared);
    const table = f.state.getVmaTable(f.owners[0]).?;
    const entry = table.entryForVa(base).?;
    var free: types.FreePageList = .{};
    _ = try f.state.replaceVmaPageWithAnonymousPrivatePage(table, entry.references.?.address_node.key.slot, base, 0x200000, &free);
    spaces[0].ptPage(pt)[0] = 0x200000 | 7;
    try expect((try f.key(0, base, .rmw_write)) == .private);
    try refs.check(f.state);
}

pub fn finalDropBranches() !void {
    var f = try Fixture.init();
    defer f.end();
    const parent = try f.anon(1);
    defer f.state.releaseNativeVmo(parent);
    for (0..3) |branch| {
        const anchor = try f.state.createNativeIdentity();
        const view = try f.state.createNativeBoundPageView(parent, 1, .{ .anchor = anchor, .origin_bytes = 0 });
        f.state.releaseNativeVmo(anchor);
        var free: types.FreePageList = .{};
        if (branch == 0) f.state.releaseNativeVmo(view) else if (branch == 1) f.state.releaseNativeVmoWithFreeList(view, &free) else {
            // A borrowed page-view normally cannot have pending owned data.
            // Inject the post-final-drop state to exercise its independent
            // completion arm without pretending it is a public operation.
            const slot = f.state.nativeVmoSlot(view).?;
            slot.references.releaseTemporary();
            slot.ref_count = 0;
            slot.pending_data_return = &free;
            f.state.pending_data_returns += 1;
            f.state.drainPendingDataReturns();
            try expectEqual(@as(usize, 0), f.state.pending_data_returns);
        }
        try expect(f.state.nativeVmoSlot(view) == null);
        try expect(f.state.nativeVmoSlot(anchor) == null);
        try expectEqual(@as(u32, 1), f.state.nativeVmoRefCount(parent).?);
        try refs.check(f.state);
    }
}

const scheduler = @import("scheduler.zig").connection;
const Front = @import("syscall/runtime.zig").CanonicalTestSupport;
const abi = @import("kernel_abi_root").runtime_abi;
const TrapFrame = @import("interrupts.zig").TrapFrame;
const NormalProbe = struct {
    var words: [1024]u32 align(4096) = @splat(0);
    var replacement_words: [1024]u32 align(4096) = @splat(1);
    var replacement: types.NativeVmoRef = .{};
    var original: types.NativeVmoRef = .{};
    var remap_growth = false;
    fn mappingChange(remove: bool, restore: bool) void {
        sys.lockKernelStateForBoot();
        defer sys.unlockKernelStateForBoot();
        std.debug.assert(vm.lockVmTransaction(fixture.owners[0]));
        defer vm.unlockVmTransaction(fixture.owners[0]);
        if (remove) {
            if (restore) fixture.map(0, base, original, 0, false) catch unreachable else {
                std.debug.assert(vm.unmapPresentVmaSource(fixture.owners[0], base, 4096));
                var free: types.FreePageList = .{};
                fixture.state.munmapRangeWithFreeList(fixture.owners[0], base, 4096, &free) catch unreachable;
            }
        } else {
            fixture.state.setVmaProtRange(fixture.owners[0], base, 4096, if (restore) .{ .read = true, .write = true } else .{}) catch unreachable;
            std.debug.assert(vm.invalidatePresentUserLinearRegionPtes(fixture.owners[0], base, 4096));
        }
        if (restore) {
            const pt = vm.ensureUserPtSlotForPd(&spaces[0], 0, 0, 2).?;
            vm.PlacementTestSupport.writeAt(&spaces[0], spaces[0].pt_store.descriptor(pt).?, 0, @intFromPtr(&words) | 7);
        }
    }
    fn afterGrowth() void {
        if (!remap_growth) return;
        remap_growth = false;
        sys.lockKernelStateForBoot();
        defer sys.unlockKernelStateForBoot();
        std.debug.assert(vm.lockAddressSpace(fixture.owners[0]));
        defer vm.unlockAddressSpace(fixture.owners[0]);
        vm.lockSharedVmObjects();
        defer vm.unlockSharedVmObjects();
        var free: types.FreePageList = .{};
        fixture.state.munmapRangeWithFreeList(fixture.owners[0], base, 4096, &free) catch unreachable;
        fixture.map(0, base, replacement, 0, false) catch unreachable;
        const pt = vm.ensureUserPtSlotForPd(&spaces[0], 0, 0, 2).?;
        vm.PlacementTestSupport.writeAt(&spaces[0], spaces[0].pt_store.descriptor(pt).?, 0, @intFromPtr(&replacement_words) | 7);
    }
    var fixture: *Fixture = undefined;
    var mode: @import("syscall/runtime.zig").FutexMode = .vma;
    var wake_result: u64 = 99;
    var interleave = false;
    var compared: std.atomic.Value(bool) = .init(false);
    var wake_started: std.atomic.Value(bool) = .init(false);
    var worker: ?std.Thread = null;
    fn racingWake() void {
        if (comptime @import("sync/lock_diagnostics.zig").enabled) @import("root").setTestLockDiagnosticsCpu(1);
        while (!compared.load(.acquire)) std.atomic.spinLoopHint();
        wake_started.store(true, .release);
        wake_result = Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, hooks(), fixture.owners[1], base + 4096, 1, .vma);
    }
    var parks: usize = 0;
    var token: u64 = 0;
    var action: enum { wake, between, timeout_signal, signal_timeout, stale_move, protect, unmap, mixed, same_key, clear_tid, publish_fail, requeue, wake_op, exec_drain, process_drain, exit_drain } = .wake;
    var descriptor: abi.FutexWakeOp = .{ .operation = 1, .operand = 1, .comparison = 0, .compare_operand = 0 };
    fn read(owner: kernel.PrincipalId, va: u64) ?u32 {
        vm.assertAddressSpaceHeld(owner);
        const page = vm.lookupUserPhysicalPageWithAddressSpaceLocked(owner, .fromInt(va & ~@as(u64, 4095)), false, false) orelse return null;
        const word: *const u32 = @ptrFromInt(page.toInt() + (va & 4095));
        const current = @atomicLoad(u32, word, .acquire);
        if (interleave) {
            // Deterministically store after the comparison load but before
            // token publication. The peer's WAKE must wait on the real F.
            @atomicStore(u32, &words[0], 1, .release);
            compared.store(true, .release);
            while (!wake_started.load(.acquire)) std.atomic.spinLoopHint();
        }
        return current;
    }
    fn atomic(owner: kernel.PrincipalId, va: u64, op: abi.FutexAtomicOperation, value: u32) ?u32 {
        vm.assertAddressSpaceHeld(owner);
        const page = vm.lookupUserPhysicalPageWithAddressSpaceLocked(owner, .fromInt(va & ~@as(u64, 4095)), true, false) orelse return null;
        const word: *u32 = @ptrFromInt(page.toInt() + (va & 4095));
        return switch (op) {
            .set => @atomicRmw(u32, word, .Xchg, value, .acq_rel),
            .add => @atomicRmw(u32, word, .Add, value, .acq_rel),
            .bit_or => @atomicRmw(u32, word, .Or, value, .acq_rel),
            .and_not => @atomicRmw(u32, word, .And, ~value, .acq_rel),
            .bit_xor => @atomicRmw(u32, word, .Xor, value, .acq_rel),
        };
    }
    fn copy(_: kernel.PrincipalId, _: u64, bytes: []u8) bool {
        @memcpy(bytes, std.mem.asBytes(&descriptor));
        return true;
    }
    fn block(frame: *TrapFrame, _: bool, _: bool, reserved: u64, _: scheduler.WaitDeadline, _: u64, _: ?scheduler.BeforeCurrentThreadLeaveCallback) bool {
        parks += 1;
        token = reserved;
        const h = hooks();
        switch (action) {
            .wake => wake_result = Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 1, mode),
            .between => { worker.?.join(); worker = null; interleave = false; },
            .stale_move => {
                scheduler.cancelCurrentWaitToken(17, reserved);
                wake_result = Front.requeue(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 0, 1, base + 4100, .vma);
            },
            .protect, .unmap => {
                mappingChange(action == .unmap, false);
                const result = keys.resolve(fixture.state, fixture.owners[0], base, false, .wait_read);
                std.debug.assert(if (result) |_| false else |err| err == error.BadMapping);
                wake_result = Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 1, .vma);
                mappingChange(action == .unmap, true);
            },
            .clear_tid => {
                @atomicStore(u32, &words[0], 7, .release);
                Front.clearTid(h, fixture.owners[1], base + 4096, .private_only);
                std.debug.assert(@atomicLoad(u32, &words[0], .acquire) == 0);
                std.debug.assert(Front.census().active == 1);
                Front.clearTid(h, fixture.owners[1], base + 4096, .vma);
                std.debug.assert(Front.census().active == 0);
                wake_result = 1;
            },
            .mixed => {
                const result = Front.requeue(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 1, 1, base + 12288, .vma);
                std.debug.assert(result == 0 -% @import("syscall/numbers.zig").syscall_err_invalid);
                std.debug.assert(Front.census().active == 1);
                wake_result = Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 1, .vma);
            },
            .same_key => {
                std.debug.assert(Front.requeue(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 0, 1, base + 4096, .vma) == 1);
                wake_result = Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 1, .vma);
            },
            .requeue => {
                const moved = Front.requeue(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 0, 1, base + 4100, .vma);
                std.debug.assert(moved == 1);
                wake_result = Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4100, 1, .vma);
            },
            .timeout_signal, .signal_timeout => {
                scheduler.PiTestSupport.blockNormal(4, 1);
                if (action == .timeout_signal) _ = scheduler.wakeExpiredTimers(1);
                _ = scheduler.deliverThreadSignal(fixture.owners[0], 4, 17, 10, @import("syscall/numbers.zig").syscall_err_not_ready);
                if (action == .signal_timeout) _ = scheduler.wakeExpiredTimers(1);
                std.debug.assert(!scheduler.waitTokenIsCurrent(fixture.owners[0], 4, 17, reserved));
                wake_result = Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 1, .vma);
                scheduler.PiTestSupport.clearSignals(4);
            },
            .publish_fail => {
                scheduler.PiTestSupport.publicationFailure(4, true);
                var operation = std.mem.zeroes(TrapFrame);
                operation.rdi = base + 4096; operation.rsi = base + 4100;
                operation.rdx = 1; operation.r8 = 1;
                std.debug.assert(Front.wakeOp(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], &operation, .vma) == 0);
                std.debug.assert(Front.census().active == 1);
                std.debug.assert(scheduler.waitTokenIsCurrent(fixture.owners[0], 4, 17, reserved));
                scheduler.PiTestSupport.publicationFailure(4, false);
                wake_result = Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], base + 4096, 1, .vma);
            },
            .wake_op => {
                var operation = std.mem.zeroes(TrapFrame);
                operation.rdi = base + 4096;
                operation.rsi = base + 4100;
                operation.rdx = 1;
                operation.r8 = 1;
                wake_result = Front.wakeOp(scheduler.wakeIfWaitingTokenGenerationWithRax, h, fixture.owners[1], &operation, .vma);
            },
            .exec_drain => {
                sys.lockKernelStateForBoot();
                defer sys.unlockKernelStateForBoot();
                std.debug.assert(vm.lockVmTransactionPair(fixture.owners[1], fixture.owners[0]));
                const prepared = vm.prepareExecMetadata(fixture.owners[1], fixture.owners[0]) catch unreachable;
                vm.unlockVmTransactionPair(fixture.owners[1], fixture.owners[0]);
                scheduler.drainCurrentExecFutex(fixture.owners[0]);
                std.debug.assert(vm.lockVmTransactionPair(fixture.owners[1], fixture.owners[0]));
                prepared.commit();
                var free: types.FreePageList = .{};
                fixture.state.replaceVmaTableForExec(fixture.owners[0], fixture.owners[1], &free) catch unreachable;
                vm.unlockVmTransactionPair(fixture.owners[1], fixture.owners[0]);
                wake_result = @intCast(Front.census().active);
            },
            .process_drain => {
                sys.lockKernelStateForBoot();
                defer sys.unlockKernelStateForBoot();
                wake_result = @intCast(scheduler.releasePrincipalThreads(fixture.owners[0]));
            },
            .exit_drain => {
                std.debug.assert(scheduler.releaseThreadGeneration(scheduler.currentThread(), 17, fixture.owners[0]));
                wake_result = @intCast(Front.census().active);
            },
        }
        frame.rax = 0;
        return true;
    }
    fn copyOut(owner: kernel.PrincipalId, va: u64, bytes: []const u8) bool {
        std.debug.assert(bytes.len == 4);
        std.debug.assert(vm.lockAddressSpace(owner));
        defer vm.unlockAddressSpace(owner);
        const page = vm.lookupUserPhysicalPageWithAddressSpaceLocked(owner, .fromInt(va & ~@as(u64, 4095)), true, false) orelse return false;
        const dst: [*]u8 = @ptrFromInt(page.toInt() + (va & 4095));
        @memcpy(dst[0..4], bytes);
        return true;
    }
    fn populate(_: kernel.PrincipalId, _: u64, _: usize, _: bool) @import("user_copy.zig").PopulateResult { return .resident; }
    const Hooks = struct {
        copy_bytes_to_user_va: *const fn(kernel.PrincipalId, u64, []const u8) bool = copyOut,
        populate_user_range: ?*const fn(kernel.PrincipalId, u64, usize, bool) @import("user_copy.zig").PopulateResult = populate,
        state: *kernel.KernelState,
        after_futex_growth: ?*const fn() void = afterGrowth,
        futex_lock_address_space: ?*const fn(kernel.PrincipalId) bool = vm.lockAddressSpace,
        futex_unlock_address_space: ?*const fn(kernel.PrincipalId) void = vm.unlockAddressSpace,
        resident_read_user_u32_with_address_space_locked: ?*const fn(kernel.PrincipalId, u64) ?u32 = read,
        resident_atomic_user_u32_with_address_space_locked: ?*const fn(kernel.PrincipalId, u64, abi.FutexAtomicOperation, u32) ?u32 = atomic,
        copy_user_bytes_from_va: *const fn(kernel.PrincipalId, u64, []u8) bool = copy,
        before_current_thread_leave: ?scheduler.BeforeCurrentThreadLeaveCallback = null,
        block_current_thread_for_event: *const fn(*TrapFrame, bool, bool, u64, scheduler.WaitDeadline, u64, ?scheduler.BeforeCurrentThreadLeaveCallback) bool = block,
    };
    fn denyAddressSpace(_: kernel.PrincipalId) bool { return false; }
    fn hooks() Hooks {
        return .{ .state = fixture.state, .futex_lock_address_space = vm.lockAddressSpace,
            .futex_unlock_address_space = vm.unlockAddressSpace,
            .resident_read_user_u32_with_address_space_locked = read,
            .resident_atomic_user_u32_with_address_space_locked = atomic,
            .copy_user_bytes_from_va = copy, .before_current_thread_leave = null, .block_current_thread_for_event = block };
    }
};

pub fn canonicalFrontend() !void {
    Front.reset();
    try scheduler.PiTestSupport.start();
    defer { Front.reset(); scheduler.PiTestSupport.end(); }
    var f = try Fixture.init();
    defer f.end();
    const runtime = @import("kernel_runtime.zig");
    const old_state = runtime.kernel_state_global;
    runtime.kernel_state_global = f.state;
    defer runtime.kernel_state_global = old_state;
    NormalProbe.fixture = &f;
    NormalProbe.words = @splat(0);
    const ram = try f.anon(1);
    defer f.state.releaseNativeVmo(ram);
    try f.state.installNativeVmoPages(ram, 0, &.{@intFromPtr(&NormalProbe.words)}, null);
    const anchor = try f.state.createNativeIdentity();
    defer f.state.releaseNativeVmo(anchor);
    const a = try f.state.createNativeBoundPageView(ram, 1, .{ .anchor = anchor, .origin_bytes = 0 });
    defer f.state.releaseNativeVmo(a);
    NormalProbe.original = a;
    const b = try f.state.createNativeBoundPageView(ram, 1, .{ .anchor = anchor, .origin_bytes = 0 });
    defer f.state.releaseNativeVmo(b);
    try f.state.installNativeVmoPageViewPages(a, 0, &.{0}, null);
    try f.state.installNativeVmoPageViewPages(b, 0, &.{0}, null);
    try f.map(0, base, a, 0, false);
    try f.map(1, base + 4096, b, 0, false);
    try f.map(0, base + 8192, ram, 0, true);
    try f.map(1, base + 12288, ram, 0, true);
    for (0..2) |i| {
        spaces[i].cr3 = @intCast(4096 * (i + 1));
        const pt = vm.ensureUserPtSlotForPd(&spaces[i], 0, 0, 2).?;
        vm.PlacementTestSupport.writeAt(&spaces[i], spaces[i].pt_store.descriptor(pt).?, i, @intFromPtr(&NormalProbe.words) | 7);
        vm.PlacementTestSupport.writeAt(&spaces[i], spaces[i].pt_store.descriptor(pt).?, i + 2, @intFromPtr(&NormalProbe.words) | 7);
    }
    sys.unlockKernelStateForBoot();
    defer sys.lockKernelStateForBoot();
    const h = NormalProbe.hooks();
    var private_no_a = h;
    private_no_a.futex_lock_address_space = NormalProbe.denyAddressSpace;
    try expectEqual(@as(u64, 0), Front.requeue(scheduler.wakeIfWaitingTokenGenerationWithRax, private_no_a, f.owners[0], base + 0x10000, 0, 0, base + 0x20000, .private_only));
    for ([_]@import("syscall/runtime.zig").FutexMode{ .vma, .private_only }) |mode| {
        scheduler.PiTestSupport.selectOwner(4, f.owners[0]);
        NormalProbe.mode = mode;
        var frame = std.mem.zeroes(TrapFrame);
        frame.rdi = base;
        NormalProbe.parks = 0;
        try expectEqual(@as(u64, 0), Front.wait(h, f.owners[0], &frame, mode));
        try expectEqual(@as(usize, 1), NormalProbe.parks);
        try expectEqual(@as(u64, if (mode == .vma) 1 else 0), NormalProbe.wake_result);
        scheduler.cancelCurrentWaitToken(17, NormalProbe.token);
        try expectEqual(@as(usize, 0), Front.census().active);
        @atomicStore(u32, &NormalProbe.words[0], 1, .release);
        frame = std.mem.zeroes(TrapFrame); frame.rdi = base;
        NormalProbe.parks = 0;
        try expectEqual(@import("syscall/numbers.zig").syscall_err_not_ready, Front.wait(h, f.owners[0], &frame, mode));
        try expectEqual(@as(usize, 0), NormalProbe.parks);
        @atomicStore(u32, &NormalProbe.words[0], 0, .release);
    }
    scheduler.PiTestSupport.selectOwner(4, f.owners[0]);
    NormalProbe.mode = .vma;
    var private_wait = std.mem.zeroes(TrapFrame); private_wait.rdi = base + 8192;
    try expectEqual(@as(u64, 0), Front.wait(h, f.owners[0], &private_wait, .vma));
    try expectEqual(@as(u64, 0), NormalProbe.wake_result);
    scheduler.cancelCurrentWaitToken(17, NormalProbe.token);
    // The wait-side terminal preflight result is invocation-local. Even with
    // no peer, RDX=0 proves that a valid outbound wake committed once.
    var compound = std.mem.zeroes(TrapFrame);
    compound.rdi = base;
    compound.rsi = base + 0x10000;
    try expectEqual(@import("syscall/numbers.zig").syscall_err_map, Front.wakeWait(h, f.owners[0], &compound, .vma, @import("syscall/numbers.zig").syscall_err_map));
    try expectEqual(@as(u64, 0), compound.rdx);
    compound = std.mem.zeroes(TrapFrame); compound.rdi = base + 0x10000; compound.rsi = base;
    try expectEqual(@import("syscall/numbers.zig").syscall_err_map, Front.wakeWait(h, f.owners[0], &compound, .vma, null));
    try expectEqual(std.math.maxInt(u64), compound.rdx);
    var operation = std.mem.zeroes(TrapFrame);
    operation.rdi = base + 0x10000; operation.rsi = base + 4; operation.r8 = 1;
    try expectEqual(0 -% @import("syscall/numbers.zig").syscall_err_map, Front.wakeOp(scheduler.wakeIfWaitingTokenGenerationWithRax, h, f.owners[0], &operation, .vma));
    try expectEqual(@as(u32, 0), NormalProbe.words[1]);
    scheduler.PiTestSupport.selectOwner(4, f.owners[0]);
    try expect(Front.prepare(.{}));
    NormalProbe.action = .between;
    NormalProbe.interleave = true;
    NormalProbe.compared.store(false, .release);
    NormalProbe.wake_started.store(false, .release);
    NormalProbe.worker = try std.Thread.spawn(.{}, NormalProbe.racingWake, .{});
    defer if (NormalProbe.worker) |worker| { worker.join(); NormalProbe.worker = null; };
    var racing = std.mem.zeroes(TrapFrame); racing.rdi = base;
    try expectEqual(@as(u64, 0), Front.wait(h, f.owners[0], &racing, .vma));
    try expectEqual(@as(u64, 1), NormalProbe.wake_result);
    scheduler.cancelCurrentWaitToken(17, NormalProbe.token);
    @atomicStore(u32, &NormalProbe.words[0], 0, .release);
    @import("syscall/runtime.zig").drainFutexThread(f.owners[0], 4, 17);
    Front.setGrowthFailure(true);
    var no_storage = std.mem.zeroes(TrapFrame); no_storage.rdi = base;
    NormalProbe.parks = 0;
    const failed_growth = Front.wait(h, f.owners[0], &no_storage, .vma);
    Front.setGrowthFailure(false);
    try expectEqual(@import("syscall/numbers.zig").syscall_err_alloc, failed_growth);
    try expectEqual(@as(usize, 0), NormalProbe.parks);
    try expectEqual(@as(usize, 0), Front.census().slots);
    try expectEqual(@as(u64, 0), Front.census().capacity);
    sys.lockKernelStateForBoot();
    NormalProbe.replacement = try f.anon(1);
    defer { sys.lockKernelStateForBoot(); f.state.releaseNativeVmo(NormalProbe.replacement); sys.unlockKernelStateForBoot(); }
    try f.state.installNativeVmoPages(NormalProbe.replacement, 0, &.{@intFromPtr(&NormalProbe.replacement_words)}, null);
    sys.unlockKernelStateForBoot();
    NormalProbe.remap_growth = true;
    var remapped = std.mem.zeroes(TrapFrame); remapped.rdi = base;
    try expectEqual(@import("syscall/numbers.zig").syscall_err_not_ready, Front.wait(h, f.owners[0], &remapped, .vma));
    try expect(!NormalProbe.remap_growth);
    try expectEqual(@as(usize, 0), Front.census().active);
    NormalProbe.mappingChange(true, false);
    NormalProbe.mappingChange(true, true);
    inline for ([_]@TypeOf(NormalProbe.action){ .timeout_signal, .signal_timeout, .stale_move, .protect, .unmap, .mixed, .same_key, .clear_tid, .requeue, .wake_op, .publish_fail, .exit_drain, .exec_drain }) |action| {
        scheduler.PiTestSupport.selectOwner(if (action == .exit_drain) 5 else 4, f.owners[0]);
        NormalProbe.mode = .vma;
        NormalProbe.action = action;
        var frame = std.mem.zeroes(TrapFrame);
        frame.rdi = base;
        try expectEqual(@as(u64, 0), Front.wait(h, f.owners[0], &frame, .vma));
        try expectEqual(@as(u64, if (action == .exec_drain or action == .exit_drain or action == .stale_move or action == .timeout_signal or action == .signal_timeout) 0 else 1), NormalProbe.wake_result);
        try expectEqual(@as(usize, 0), Front.census().active);
        if (action != .exec_drain and action != .exit_drain) scheduler.cancelCurrentWaitToken(17, NormalProbe.token);
    }
    try expectEqual(@as(u32, 2), NormalProbe.words[1]);
    try expectEqual(@as(usize, 0), Front.census().slots);
    try expectEqual(@as(usize, 0), Front.census().cached);
    try expectEqual(@as(u64, 0), Front.census().capacity);
    try expectEqual(@as(usize, 0), Front.census().drafts);
    NormalProbe.action = .wake;

}

pub fn canonicalSharedTransfer() !void {
    Front.reset();
    try scheduler.PlainWakeTestSupport.start();
    defer scheduler.PlainWakeTestSupport.end();
    var f = try Fixture.init();
    defer f.end();
    defer Front.reset();
    NormalProbe.fixture = &f;
    NormalProbe.words = @splat(0);
    const ram = try f.anon(1);
    defer f.state.releaseNativeVmo(ram);
    try f.state.installNativeVmoPages(ram, 0, &.{@intFromPtr(&NormalProbe.words)}, null);
    try f.map(0, base, ram, 0, false);
    try f.map(0, base + 4096, ram, 0, false);
    spaces[0].cr3 = 0x1000;
    const pt = vm.ensureUserPtSlotForPd(&spaces[0], 0, 0, 2).?;
    for (0..2) |i| vm.PlacementTestSupport.writeAt(&spaces[0], spaces[0].pt_store.descriptor(pt).?, i, @intFromPtr(&NormalProbe.words) | 7);
    sys.unlockKernelStateForBoot();
    defer sys.lockKernelStateForBoot();
    try expect(Front.prepare(.{}));
    const h = NormalProbe.hooks();
    // Keep the caller's reused slot BEFORE its peer in the real key bucket.
    // A missing owner/token self exclusion would consume slot 4's own wake.
    try Front.seed(h, f.owners[0], 4, 1, base, 99);
    try Front.seed(h, f.owners[0], 5, 17, base + 4096, 11);
    scheduler.PlainWakeTestSupport.resetTransferCalls();
    var frame = std.mem.zeroes(TrapFrame);
    frame.rdi = base + 4096;
    frame.rsi = base;
    _ = Front.transferWakeWait(h, f.owners[0], &frame);
    try expectEqual(@as(usize, 1), scheduler.PlainWakeTestSupport.transferCalls());
    try expectEqual(@as(u64, 1), scheduler.PlainWakeTestSupport.savedCommitment());
    try expectEqual(@as(usize, 5), scheduler.currentThread());
    try expectEqual(@as(usize, 1), Front.census().active);
    try expectEqual(@as(u64, 1), Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, h, f.owners[0], base + 4096, 1, .vma));
    @import("syscall/runtime.zig").drainFutexThread(f.owners[0], 4, 1);
    @import("syscall/runtime.zig").drainFutexThread(f.owners[0], 5, 17);
    try expectEqual(@as(usize, 0), Front.census().active);
    try expectEqual(@as(usize, 0), Front.census().slots);
}

pub fn canonicalProcessDrain() !void {
    Front.reset();
    try scheduler.PlainWakeTestSupport.start();
    defer scheduler.PlainWakeTestSupport.end();
    var f = try Fixture.init();
    defer f.end();
    defer Front.reset();
    const runtime = @import("kernel_runtime.zig");
    const old_state = runtime.kernel_state_global;
    runtime.kernel_state_global = f.state;
    defer runtime.kernel_state_global = old_state;
    NormalProbe.fixture = &f;
    NormalProbe.words = @splat(0);
    const ram = try f.anon(1);
    defer f.state.releaseNativeVmo(ram);
    try f.state.installNativeVmoPages(ram, 0, &.{@intFromPtr(&NormalProbe.words)}, null);
    try f.map(0, base, ram, 0, false);
    spaces[0].cr3 = 0x1000;
    const pt = vm.ensureUserPtSlotForPd(&spaces[0], 0, 0, 2).?;
    vm.PlacementTestSupport.writeAt(&spaces[0], spaces[0].pt_store.descriptor(pt).?, 0, @intFromPtr(&NormalProbe.words) | 7);
    sys.unlockKernelStateForBoot();
    defer sys.lockKernelStateForBoot();
    NormalProbe.action = .process_drain;
    defer NormalProbe.action = .wake;
    var frame = std.mem.zeroes(TrapFrame); frame.rdi = base;
    try expectEqual(@as(u64, 0), Front.wait(NormalProbe.hooks(), f.owners[0], &frame, .vma));
    try expectEqual(@as(u64, 2), NormalProbe.wake_result);
    try expect(!scheduler.waitTokenIsCurrent(f.owners[0], 4, 1, NormalProbe.token));
    try expectEqual(@as(usize, 0), Front.census().active);
    try expectEqual(@as(usize, 0), Front.census().slots);
    try expectEqual(@as(u64, 0), Front.census().capacity);
}

// Only privileged alias installation is emulated: every copy, fault/COW,
// PTE permission check and cache-policy decision uses production code.
const CopyBackend = struct {
    const linux = std.os.linux;
    const copy = @import("user_copy.zig");
    var fd: i32 = -1;
    var memory: []align(4096) u8 = undefined;
    var window: []align(4096) u8 = undefined;
    var ptes: [512]u64 = @splat(0);
    var cr3: u64 = 0;
    fn start(f: *Fixture, free: *kernel.FreePageList) !void {
        const raw = linux.memfd_create("futex-copy", 0);
        try expect(linux.errno(raw) == .SUCCESS);
        fd = @intCast(raw);
        try expect(linux.errno(linux.ftruncate(fd, 32 * 4096)) == .SUCCESS);
        const addr = linux.mmap(null, 32 * 4096, .{ .READ = true, .WRITE = true }, .{ .TYPE = .SHARED }, fd, 0);
        try expect(linux.errno(addr) == .SUCCESS);
        memory = @as([*]align(4096) u8, @ptrFromInt(addr))[0 .. 32 * 4096];
        const alias = linux.mmap(null, 8 * 4096, .{ .READ = true, .WRITE = true }, .{ .TYPE = .PRIVATE, .ANONYMOUS = true }, -1, 0);
        try expect(linux.errno(alias) == .SUCCESS);
        window = @as([*]align(4096) u8, @ptrFromInt(alias))[0 .. 8 * 4096];
        ptes = @splat(0);
        free.* = .{};
        try free.installRegions(&.{.{ .id = 0, .start = addr, .end = addr + memory.len }});
        try free.seedContiguousRange(addr, 32);
        copy.publishRamCacheSnapshot(null);
        copy.init(.{ .state = f.state, .free_list = free, .physical_map_limit = 1 << 52,
            .phys_copy_window_va = alias, .page_present = 1, .page_rw = 2,
            .kernel_cr3_value = &cr3, .user_space_cr3_for_principal = userCr3,
            .phys_copy_window_pt = &ptes, .read_cr3 = readCr3, .write_cr3 = writeCr3, .invlpg = invalidate });
    }
    fn end() void {
        copy.publishRamCacheSnapshot(null);
        _ = linux.munmap(window.ptr, window.len);
        _ = linux.munmap(memory.ptr, memory.len);
        _ = linux.close(fd);
    }
    fn readCr3() u64 { return cr3; }
    fn writeCr3(value: u64) void { cr3 = value; }
    fn userCr3(owner: kernel.PrincipalId) u64 { return spaces[kernel.processIndexFromPrincipal(owner).?].cr3; }
    fn invalidate(va: u64) void {
        if (va < @intFromPtr(window.ptr) or va >= @intFromPtr(window.ptr) + window.len) return;
        const slot = (va - @intFromPtr(window.ptr)) / 4096;
        const pa = ptes[slot] & 0x000f_ffff_ffff_f000;
        if (ptes[slot] & 1 == 0) return;
        std.debug.assert(pa >= @intFromPtr(memory.ptr) and pa < @intFromPtr(memory.ptr) + memory.len);
        const result = linux.mmap(@ptrFromInt(va), 4096, .{ .READ = true, .WRITE = true },
            .{ .TYPE = .SHARED, .FIXED = true }, fd, @intCast(pa - @intFromPtr(memory.ptr)));
        std.debug.assert(result == va);
    }
};

const PrivateProbe = struct {
    const diag = @import("sync/lock_diagnostics.zig");
    var v_locks: usize = 0;
    var all_locks: usize = 0;
    var owner: kernel.PrincipalId = undefined;
    var va: u64 = base;
    var token: u64 = 0;
    fn observe(key: diag.order.Key) void {
        all_locks += 1;
        if (key.class == .shared_vm or key.class == .vma_directory) v_locks += 1;
    }
    fn block(frame: *TrapFrame, _: bool, _: bool, reserved: u64, _: scheduler.WaitDeadline, _: u64, _: ?scheduler.BeforeCurrentThreadLeaveCallback) bool {
        token = reserved;
        std.debug.assert(Front.census().active == 1);
        std.debug.assert(Front.wake(scheduler.wakeIfWaitingTokenGenerationWithRax, .{}, owner, va, 1, .private_only) == 1);
        frame.rax = 0;
        return true;
    }
};

pub fn privateAdmission() !void {
    const copy = @import("user_copy.zig");
    const diag = PrivateProbe.diag;
    Front.reset();
    try scheduler.PiTestSupport.start();
    defer { Front.reset(); scheduler.PiTestSupport.end(); }
    var f = try Fixture.init();
    defer f.end();
    const kr = @import("kernel_runtime.zig");
    const saved_state = kr.kernel_state_global;
    kr.kernel_state_global = f.state;
    defer kr.kernel_state_global = saved_state;
    defer Front.reset();
    const free = try std.testing.allocator.create(kernel.FreePageList);
    defer std.testing.allocator.destroy(free);
    try CopyBackend.start(&f, free);
    defer CopyBackend.end();
    const pa = (try f.state.allocPhysicalPage(free)).paddr;
    const ref = try f.anon(1);
    defer f.state.releaseNativeVmo(ref);
    try f.state.installNativeVmoPages(ref, 0, &.{pa}, null);
    try f.map(0, base, ref, 0, true);
    spaces[0].cr3 = 4096;
    const pt = vm.ensureUserPtSlotForPd(&spaces[0], 0, 0, 2).?;
    const descriptor = spaces[0].pt_store.descriptor(pt).?;
    const word: *u32 = @ptrFromInt(pa);
    word.* = 0;
    const H = struct {
        state: *kernel.KernelState,
        copy_user_bytes_from_va: *const fn(kernel.PrincipalId, u64, []u8) bool = copy.copyUserBytesFromVa,
        futex_lock_address_space: ?*const fn(kernel.PrincipalId) bool = vm.lockAddressSpace,
        futex_unlock_address_space: ?*const fn(kernel.PrincipalId) void = vm.unlockAddressSpace,
        resident_read_user_u32_with_address_space_locked: ?*const fn(kernel.PrincipalId, u64) ?u32 = copy.readUserU32ResidentWithAddressSpaceLocked,
        before_current_thread_leave: ?scheduler.BeforeCurrentThreadLeaveCallback = null,
        block_current_thread_for_event: *const fn(*TrapFrame, bool, bool, u64, scheduler.WaitDeadline, u64, ?scheduler.BeforeCurrentThreadLeaveCallback) bool = PrivateProbe.block,
    };
    const h = H{ .state = f.state };
    sys.unlockKernelStateForBoot();
    defer sys.lockKernelStateForBoot();
    PrivateProbe.owner = f.owners[0];
    scheduler.PiTestSupport.selectOwner(4, f.owners[0]);
    // WC PTE, WC policy, and a resident PTE without a VMA are old-reader
    // admissions. Canonical VMA mode deliberately rejects these conditions.
    const policy = @import("memory/ram_cache_policy.zig");
    const spans = [_]policy.Span{.{ .base = pa, .bytes = 4096, .owner = 9, .mode = .wc, .pat_slot = 4 }};
    const cached: policy.Snapshot = .{ .policy = &spans };
    for (0..4) |condition| {
        vm.PlacementTestSupport.writeAt(&spaces[0], descriptor, 0, pa | 7 | (if (condition == 1) @as(u64, 128) else 0));
        copy.publishRamCacheSnapshot(if (condition == 2) &cached else null);
        PrivateProbe.va = base + (if (condition == 3) @as(u64, 4096) else 0);
        vm.PlacementTestSupport.writeAt(&spaces[0], descriptor, 1, pa | 7);
        PrivateProbe.all_locks = 0;
        PrivateProbe.v_locks = 0;
        const calls = Front.resolverCalls();
        if (comptime diag.enabled) diag.test_acquired = PrivateProbe.observe;
        defer if (comptime diag.enabled) { diag.test_acquired = null; };
        for (0..16) |_| {
            var frame = std.mem.zeroes(TrapFrame);
            frame.rdi = PrivateProbe.va;
            const result = Front.publicWait(h, f.owners[0], &frame);
            if (result != 0) std.debug.print("private WAIT failed condition={} status={}\n", .{condition,result});
            try expectEqual(@as(u64, 0), result);
            scheduler.cancelCurrentWaitToken(17, PrivateProbe.token);
            frame = std.mem.zeroes(TrapFrame);
            frame.rdi = PrivateProbe.va + 4;
            frame.rsi = PrivateProbe.va;
            try expectEqual(@as(u64, 0), Front.publicWakeWait(h, f.owners[0], &frame));
            try expectEqual(@as(u64, 0), frame.rdx);
            scheduler.cancelCurrentWaitToken(17, PrivateProbe.token);
        }
        if (comptime diag.enabled) diag.test_acquired = null;
        if (comptime diag.enabled) std.debug.print("S3F private condition={} WAIT+WAKE and WAKE_WAIT+WAKE rounds=16 locks={} V={} resolver={}\n", .{condition, PrivateProbe.all_locks, PrivateProbe.v_locks, Front.resolverCalls() - calls});
        try expectEqual(calls, Front.resolverCalls());
        try expectEqual(@as(usize, 0), PrivateProbe.v_locks);
    }
}

const ClearProbe = struct {
    var h: sys.Hooks = undefined;
    var owner: kernel.PrincipalId = undefined;
    var va: u64 = base;
    var token: u64 = 0;
    var via_exit = false;
    var internal_vma = false;
    var pi_guard = false;
    var pi_word: *u32 = undefined;
    fn cas(_: kernel.PrincipalId, _: u64, expected: u32, desired: u32) ?u32 {
        const old = pi_word.*;
        if (old == expected) pi_word.* = desired;
        return old;
    }
    fn block(frame: *TrapFrame, _: bool, _: bool, reserved: u64, _: scheduler.WaitDeadline, _: u64, _: ?scheduler.BeforeCurrentThreadLeaveCallback) bool {
        token = reserved;
        sys.lockKernelStateForBoot();
        defer sys.unlockKernelStateForBoot();
        if (pi_guard) {
            scheduler.PiTestSupport.selectOwner(7, owner);
            scheduler.PiTestSupport.selectOwner(6, owner);
            pi_word.* = 8;
            const key: scheduler.PiKey = .{ .principal = @intFromEnum(owner), .address = va, .backing_index = 0, .backing_generation = 1 };
            var result = scheduler.futexPiOperation(owner, key, .lock, 8, cas);
            if (result == .need_storage) {
                std.debug.assert(scheduler.prepareFutexPiStorage(slots.hostTestAllocator()));
                result = scheduler.futexPiOperation(owner, key, .lock, 8, cas);
            }
            std.debug.assert(result == .wait and scheduler.futexPiHasAddress(owner, va));
            scheduler.PiTestSupport.selectOwner(4, owner);
        }
        if (via_exit) {
            scheduler.PiTestSupport.selectOwner(5, owner);
            var exiting = std.mem.zeroes(TrapFrame);
            exiting.rax = @import("syscall/numbers.zig").syscall_thread_exit;
            exiting.rsi = va;
            exiting.rdx = @import("kernel_abi_root").process_abi.thread_exit_flag_clear_tid;
            scheduler.test_exit_after_publication = true;
            defer scheduler.test_exit_after_publication = false;
            _ = @import("syscall/process.zig").dispatch(&h, h.state, owner, &exiting).?;
            scheduler.PiTestSupport.selectOwner(4, owner);
        } else if (internal_vma) Front.clearTid(&h, owner, va, .vma) else @import("syscall/runtime.zig").clearTidAndWake(&h, owner, va);
        std.debug.assert(Front.census().active == @as(usize, if (pi_guard) 1 else 0));
        if (pi_guard) {
            @import("syscall/runtime.zig").drainFutexThread(owner, 4, 17);
            std.debug.assert(scheduler.releaseThreadGeneration(6, 17, owner));
        }
        frame.rax = 0;
        return true;
    }
};

pub fn clearTidCopy() !void {
    const copy = @import("user_copy.zig");
    // Run the real public helper and the THREAD_EXIT body for each case.
    for (0..3) |entry| {
        const via_exit = entry == 1;
        for (0..(if (entry == 2) @as(usize, 2) else 4)) |condition| {
            std.debug.print("clear case entry={} condition={}\n", .{entry,condition});
            Front.reset();
            try scheduler.PiTestSupport.start();
            defer { Front.reset(); scheduler.PiTestSupport.end(); }
            var f = try Fixture.init();
            defer f.end();
            const kr = @import("kernel_runtime.zig");
            const saved = kr.kernel_state_global;
            kr.kernel_state_global = f.state;
            defer kr.kernel_state_global = saved;
            defer Front.reset();
            const free = try std.testing.allocator.create(kernel.FreePageList);
            defer std.testing.allocator.destroy(free);
            try CopyBackend.start(&f, free);
            defer CopyBackend.end();
            const ref = try f.anon(1);
            defer f.state.releaseNativeVmo(ref);
            f.state.nativeVmoSlot(ref).?.zero_on_demand = true;
            const va: u64 = if (condition == 3) 0x8000 else base;
            try f.map(0, va, ref, 0, true);
            @constCast(f.state.vmaEntryForVaConst(f.owners[0], va).?).flags.anonymous = true;
            var parent_pa: ?u64 = null;
            var owner = f.owners[0];
            if (condition == 1) {
                const pa = (try f.state.allocPhysicalPage(free)).paddr;
                const word: *u32 = @ptrFromInt(pa);
                word.* = 0x12345678;
                try f.state.installNativeVmoPages(ref, 0, &.{pa}, null);
                try f.state.cloneVmaTableForFork(f.owners[0], f.owners[1]);
                f.state.markForkCowVmasCommitted(f.owners[0]);
                owner = f.owners[1];
                parent_pa = pa;
            }
            if (condition == 2) try f.state.setVmaProtRange(owner, va, 4096, .{ .write = true });
            for (0..2) |i| spaces[i].cr3 = @intCast((i + 1) * 4096);
            const index: usize = if (condition == 1) 1 else 0;
            if (parent_pa) |pa| {
                const pt = vm.ensureUserPtSlotForPd(&spaces[index], 0, 0, @intCast(va >> 21)).?;
                vm.PlacementTestSupport.writeAt(&spaces[index], spaces[index].pt_store.descriptor(pt).?, @intCast((va >> 12) & 511), pa | 5);
            }
            ClearProbe.h = undefined;
            ClearProbe.h.state = f.state;
            ClearProbe.h.free_list = free;
            ClearProbe.h.user_spaces = &directory;
            ClearProbe.h.populate_user_range = copy.populateUserRange;
            ClearProbe.h.copy_bytes_to_user_va = copy.copyBytesToUserVa;
            ClearProbe.h.copy_user_bytes_from_va = copy.copyUserBytesFromVa;
            ClearProbe.h.futex_lock_address_space = vm.lockAddressSpace;
            ClearProbe.h.futex_unlock_address_space = vm.unlockAddressSpace;
            ClearProbe.h.resident_read_user_u32_with_address_space_locked = copy.readUserU32ResidentWithAddressSpaceLocked;
            ClearProbe.h.resident_atomic_user_u32_with_address_space_locked = copy.atomicUserU32ResidentWithAddressSpaceLocked;
            ClearProbe.h.before_current_thread_leave = null;
            ClearProbe.h.reacquire_kernel_state_lock = null;
            ClearProbe.h.block_current_thread_for_event = ClearProbe.block;
            ClearProbe.owner = owner;
            ClearProbe.va = va;
            ClearProbe.via_exit = via_exit;
            ClearProbe.internal_vma = entry == 2;
            ClearProbe.pi_guard = condition == 3;
            scheduler.PiTestSupport.selectOwner(5, owner);
            scheduler.PiTestSupport.selectOwner(4, owner);
            sys.unlockKernelStateForBoot();
            defer sys.lockKernelStateForBoot();
            // For missing/WO pages WAIT itself cannot register until mapped.
            // Register on a second resident alias word, then retire that PTE:
            // the queued private key remains valid across this VM change.
            const scratch = (try f.state.allocPhysicalPage(free)).paddr;
            @as(*u32, @ptrFromInt(scratch)).* = 0;
            const pt = vm.ensureUserPtSlotForPd(&spaces[index], 0, 0, @intCast(va >> 21)).?;
            const desc = spaces[index].pt_store.descriptor(pt).?;
            const slot: usize = @intCast((va >> 12) & 511);
            var old_pte = spaces[index].ptPage(pt)[slot];
            if (condition == 2 or condition == 3) {
                const data_pa = (try f.state.allocPhysicalPage(free)).paddr;
                @as(*u32, @ptrFromInt(data_pa)).* = 99;
                old_pte = data_pa | 7;
                ClearProbe.pi_word = @ptrFromInt(data_pa);
            }
            vm.PlacementTestSupport.writeAt(&spaces[index], desc, slot, scratch | 7);
            // The park callback restores the actual pre-exit PTE before copy.
            ClearProbeRestore.old_pte = old_pte;
            ClearProbeRestore.space = &spaces[index];
            ClearProbeRestore.desc = desc;
            ClearProbeRestore.slot = slot;
            var wait_hooks = ClearProbe.h;
            wait_hooks.block_current_thread_for_event = ClearProbeRestore.block;
            var frame = std.mem.zeroes(TrapFrame); frame.rdi = va;
            try expectEqual(@as(u64, 0), Front.publicWait(&wait_hooks, owner, &frame));
            scheduler.cancelCurrentWaitToken(17, ClearProbe.token);
            const result = vm.presentUserPagePaddr(owner, va).?;
            try expectEqual(@as(u32, 0), @as(*const u32, @ptrFromInt(result)).*);
            if (parent_pa) |pa| {
                try expect(result != pa);
                try expectEqual(@as(u32, 0x12345678), @as(*const u32, @ptrFromInt(pa)).*);
            }
        }
    }
}
const ClearProbeRestore = struct {
    var old_pte: u64 = 0;
    var space: *vm.UserAddressSpace = undefined;
    var desc: @TypeOf(spaces[0].pt_store.descriptor(0).?) = undefined;
    var slot: usize = 0;
    fn block(frame: *TrapFrame, a: bool, b: bool, token: u64, d: scheduler.WaitDeadline, r: u64, cb: ?scheduler.BeforeCurrentThreadLeaveCallback) bool {
        std.debug.assert(vm.lockAddressSpace(ClearProbe.owner));
        vm.PlacementTestSupport.writeAt(space, desc, slot, old_pte);
        vm.unlockAddressSpace(ClearProbe.owner);
        return ClearProbe.block(frame, a, b, token, d, r, cb);
    }
};

const ExecAllocator = struct {
    const storage = @import("memory/owned_storage.zig");
    var calls: usize = 0;
    var fail_at: ?usize = null;
    var context: u8 = 0;
    fn acquire(_: *anyopaque, pages: usize) ?storage.MappedExtent {
        calls += 1;
        if (fail_at == calls) return null;
        const host = slots.hostTestAllocator();
        return host.acquire(host.context, pages);
    }
    fn release(_: *anyopaque, extent: storage.PhysicalExtent) bool {
        const host = slots.hostTestAllocator();
        return host.release(host.context, extent);
    }
    fn allocator() storage.Allocator { return .{ .context = &context, .acquire = acquire, .release = release }; }
};
const ExecProbe = struct {
    var h: sys.Hooks = undefined;
    var f: *Fixture = undefined;
    var process_fd: types.Fd = 0;
    var thread_fd: types.Fd = 0;
    var failure: usize = 0;
    var token: u64 = 0;
    fn invoke() u64 {
        var frame = std.mem.zeroes(TrapFrame);
        frame.rax = @import("syscall/numbers.zig").syscall_process_exec_from;
        frame.rdi = process_fd;
        frame.rsi = thread_fd;
        return @import("syscall/process.zig").dispatch(&h, f.state, f.owners[0], &frame).?;
    }
    fn block(frame: *TrapFrame, _: bool, _: bool, reserved: u64, _: scheduler.WaitDeadline, _: u64, _: ?scheduler.BeforeCurrentThreadLeaveCallback) bool {
        token = reserved;
        sys.lockKernelStateForBoot();
        defer sys.unlockKernelStateForBoot();
        const old_cr3 = spaces[0].cr3;
        const old_page = vm.presentUserPagePaddr(f.owners[0], base);
        const old_vma = f.state.vmaEntryForVaConst(f.owners[0], base).?.vmo;
        // Exercise allocator failures separately at every actual grant in the
        // prepare path, plus both physical-address validations.
        ExecAllocator.calls = 0;
        translate_count = 0;
        if (failure < 9) ExecAllocator.fail_at = failure + 1 else {
            fail_translate = if (failure < 11) failure - 8 else failure - 10;
            invalid_translate = failure >= 11;
        }
        const status = invoke();
        std.debug.print("exec stage={} failed status={} allocations={} translations={}\n", .{failure,status,ExecAllocator.calls,translate_count});
        ExecAllocator.fail_at = null;
        fail_translate = null;
        invalid_translate = false;
        if (status == 0) {
            // Caller enumerates exactly the grants reached by preparation.
            @panic("exec failure injection did not reach a fallible stage");
        }
        std.debug.assert(scheduler.waitTokenIsCurrent(f.owners[0], 4, 17, reserved));
        std.debug.assert(Front.census().active == 1);
        std.debug.assert(spaces[0].cr3 == old_cr3);
        std.debug.assert(vm.presentUserPagePaddr(f.owners[0], base) == old_page);
        std.debug.assert(spaces[0].reservation_draft.live == 0);
        std.debug.assert(f.state.vmaEntryForVaConst(f.owners[0], base).?.vmo.index == old_vma.index);
        // Keep the original registration live until successful retry drains it.
        ExecAllocator.calls = 0;
        std.debug.assert(invoke() == 0);
        std.debug.print("exec stage={} retry allocations={}\n", .{failure, ExecAllocator.calls});
        std.debug.assert(Front.census().active == 0);
        std.debug.assert(!scheduler.waitTokenIsCurrent(f.owners[0], 4, 17, reserved));
        std.debug.assert(@import("user_copy.zig").populateUserRange(f.owners[0], base, 4, false) == .resident);
        PrivateProbe.owner = f.owners[0];
        PrivateProbe.va = base;
        var new_hooks = h;
        new_hooks.block_current_thread_for_event = PrivateProbe.block;
        var new_wait = std.mem.zeroes(TrapFrame); new_wait.rdi = base;
        std.debug.assert(Front.publicWait(&new_hooks, f.owners[0], &new_wait) == 0);
        scheduler.cancelCurrentWaitToken(17, PrivateProbe.token);
        frame.rax = 0;
        return true;
    }
};

pub fn publicExecFailures() !void {
    if (comptime !@import("sync/lock_diagnostics.zig").enabled) return;
    const copy = @import("user_copy.zig");
    // Nine grants cover the reservation body/directory and PDP storage.
    // Both translated addresses are also tested as null and out of range.
    // No production failure flag bypasses the allocator or translator.
    for (0..13) |failure| {
        std.debug.print("exec prepare failure stage={}\n", .{failure});
        Front.reset();
        try scheduler.PiTestSupport.start();
        defer { Front.reset(); scheduler.PiTestSupport.end(); }
        var f = try Fixture.init();
        defer f.end();
        const kr = @import("kernel_runtime.zig");
        const saved = kr.kernel_state_global;
        kr.kernel_state_global = f.state;
        defer kr.kernel_state_global = saved;
        defer Front.reset();
        const free = try std.testing.allocator.create(kernel.FreePageList);
        defer std.testing.allocator.destroy(free);
        try CopyBackend.start(&f, free);
        defer CopyBackend.end();
        const ref = try f.anon(1);
        defer f.state.releaseNativeVmo(ref);
        const pa = (try f.state.allocPhysicalPage(free)).paddr;
        @as(*u32, @ptrFromInt(pa)).* = 0;
        try f.state.installNativeVmoPages(ref, 0, &.{pa}, null);
        try f.map(0, base, ref, 0, true);
        try f.map(1, base, ref, 0, true);
        spaces[0].cr3 = 4096; spaces[1].cr3 = 8192;
        const pt = vm.ensureUserPtSlotForPd(&spaces[0], 0, 0, 2).?;
        vm.PlacementTestSupport.writeAt(&spaces[0], spaces[0].pt_store.descriptor(pt).?, 0, pa | 7);
        try expect(vm.reserveUserMapping(f.owners[1], base, 1, .linear_region, true));
        try scheduler.PiTestSupport.preparePublicExec(f.owners[0], f.owners[1]);
        ExecProbe.process_fd = try f.state.createProcessFd(f.owners[0], .{ .principal_raw = @intFromEnum(f.owners[1]) }, .{ .close = true, .kill = true, .set_context = true }, .{}, 16);
        ExecProbe.thread_fd = try f.state.createThreadFd(f.owners[0], .{ .owner_principal_raw = @intFromEnum(f.owners[1]), .thread_index = 5, .thread_generation = 17 }, .{ .close = true, .set_context = true }, .{}, 16);
        ExecProbe.h = undefined;
        ExecProbe.h.state = f.state;
        ExecProbe.h.free_list = free;
        ExecProbe.h.user_spaces = &directory;
        ExecProbe.h.copy_bytes_to_user_va = copy.copyBytesToUserVa;
        ExecProbe.h.copy_user_bytes_from_va = copy.copyUserBytesFromVa;
        ExecProbe.h.futex_lock_address_space = vm.lockAddressSpace;
        ExecProbe.h.futex_unlock_address_space = vm.unlockAddressSpace;
        ExecProbe.h.resident_read_user_u32_with_address_space_locked = copy.readUserU32ResidentWithAddressSpaceLocked;
        ExecProbe.h.before_current_thread_leave = null;
        ExecProbe.h.block_current_thread_for_event = ExecProbe.block;
        ExecProbe.f = &f;
        ExecProbe.failure = failure;
        sys.unlockKernelStateForBoot();
        defer sys.lockKernelStateForBoot();
        var frame = std.mem.zeroes(TrapFrame); frame.rdi = base;
        try expectEqual(@as(u64, 0), Front.publicWait(&ExecProbe.h, f.owners[0], &frame));
    }
}

// Only descriptor copy and wake publication are observed; queue selection,
// VMA/PTE permission, window and RMW use the production implementations.
const PrivateOpProbe = struct {
    var descriptor: abi.FutexWakeOp = .{ .operation = 1, .operand = 3, .comparison = 0, .compare_operand = 2 };
    var word: *u32 = undefined;
    var wakes: usize = 0;
    var reads: usize = 0;
    var locks: usize = 0;
    fn copyDescriptor(_: kernel.PrincipalId, _: u64, output: []u8) bool {
        @memcpy(output, std.mem.asBytes(&descriptor));
        return true;
    }
    fn wake(_: usize, _: u32, _: kernel.PrincipalId, _: u64, _: u64) scheduler.KeyedWakeResult {
        std.debug.assert(word.* == 5);
        wakes += 1;
        return .woke;
    }
    fn read(owner: kernel.PrincipalId, va: u64) ?u32 {
        reads += 1;
        return CopyBackend.copy.readUserU32ResidentWithAddressSpaceLocked(owner, va);
    }
    fn lock(owner: kernel.PrincipalId) bool {
        locks += 1;
        return vm.lockAddressSpace(owner);
    }
};

pub fn privateWakeOpPi() !void {
    const copy = CopyBackend.copy;
    const P = PrivateOpProbe;
    const sc = @import("syscall/numbers.zig");
    Front.reset();
    try scheduler.PiTestSupport.start();
    defer { Front.reset(); scheduler.PiTestSupport.end(); }
    var f = try Fixture.init();
    defer f.end();
    const kr = @import("kernel_runtime.zig");
    const saved = kr.kernel_state_global;
    kr.kernel_state_global = f.state;
    defer kr.kernel_state_global = saved;
    const free = try std.testing.allocator.create(kernel.FreePageList);
    defer std.testing.allocator.destroy(free);
    try CopyBackend.start(&f, free);
    defer CopyBackend.end();
    const pa = (try f.state.allocPhysicalPage(free)).paddr;
    const ref = try f.anon(1);
    defer f.state.releaseNativeVmo(ref);
    try f.state.installNativeVmoPages(ref, 0, &.{pa}, null);
    try f.map(0, base, ref, 0, true);
    const entry = @constCast(f.state.vmaEntryForVaConst(f.owners[0], base).?);
    entry.prot.read = false;
    spaces[0].cr3 = 4096;
    const pt = vm.ensureUserPtSlotForPd(&spaces[0], 0, 0, 2).?;
    const desc = spaces[0].pt_store.descriptor(pt).?;
    P.word = @ptrFromInt(pa);
    const H = struct {
        state: *kernel.KernelState,
        copy_user_bytes_from_va: *const fn(kernel.PrincipalId, u64, []u8) bool = P.copyDescriptor,
        futex_lock_address_space: ?*const fn(kernel.PrincipalId) bool = P.lock,
        futex_unlock_address_space: ?*const fn(kernel.PrincipalId) void = vm.unlockAddressSpace,
        resident_atomic_user_u32_with_address_space_locked: ?*const fn(kernel.PrincipalId, u64, abi.FutexAtomicOperation, u32) ?u32 = copy.atomicUserU32ResidentWithAddressSpaceLocked,
        resident_read_user_u32_with_address_space_locked: ?*const fn(kernel.PrincipalId, u64) ?u32 = P.read,
        before_current_thread_leave: ?scheduler.BeforeCurrentThreadLeaveCallback = null,
        block_current_thread_for_event: *const fn(*TrapFrame, bool, bool, u64, scheduler.WaitDeadline, u64, ?scheduler.BeforeCurrentThreadLeaveCallback) bool = PrivateProbe.block,
    };
    const h = H{ .state = f.state };
    sys.unlockKernelStateForBoot();
    defer sys.lockKernelStateForBoot();
    scheduler.PiTestSupport.selectOwner(4, f.owners[0]);
    for (0..3) |condition| {
        Front.reset();
        P.word.* = 2;
        P.wakes = 0;
        vm.PlacementTestSupport.writeAt(&spaces[0], desc, 0, pa | 7 | (if (condition == 1) @as(u64, 128) else 0));
        var frame = std.mem.zeroes(TrapFrame);
        // First has no mapping/range admission, only null/alignment checks.
        frame.rdi = if (condition == 2) 0xffff800000000000 else base + 4096;
        frame.rsi = base; frame.rdx = 1; frame.r10 = 1;
        Front.seedPrivate(f.owners[0], frame.rdi, 0);
        Front.seedPrivate(f.owners[0], frame.rsi, 1);
        const calls = Front.resolverCalls();
        try expectEqual(@as(u64, 2), Front.publicWakeOp(P.wake, h, f.owners[0], &frame));
        try expectEqual(@as(u32, 5), P.word.*);
        try expectEqual(@as(usize, 2), P.wakes);
        try expectEqual(calls, Front.resolverCalls());
    }
    Front.reset();
    scheduler.PiTestSupport.selectOwner(7, f.owners[0]);
    scheduler.PiTestSupport.selectOwner(6, f.owners[0]);
    ClearProbe.pi_word = P.word;
    P.word.* = 8;
    const key: scheduler.PiKey = .{ .principal = @intFromEnum(f.owners[0]), .address = base, .backing_index = 0, .backing_generation = 1 };
    var result = scheduler.futexPiOperation(f.owners[0], key, .lock, 8, ClearProbe.cas);
    if (result == .need_storage) {
        try expect(scheduler.prepareFutexPiStorage(slots.hostTestAllocator()));
        result = scheduler.futexPiOperation(f.owners[0], key, .lock, 8, ClearProbe.cas);
    }
    try expect(result == .wait and scheduler.futexPiHasAddress(f.owners[0], base));
    const pi_value = P.word.*;
    // PI state owns a live address until release, and must be drained before
    // the fixture tears down its VMA graph even if an assertion fails.
    defer {
        sys.lockKernelStateForBoot();
        _ = scheduler.releaseThreadGeneration(6, 17, f.owners[0]);
        sys.unlockKernelStateForBoot();
    }
    scheduler.PiTestSupport.selectOwner(4, f.owners[0]);
    for (0..2) |missing| {
        vm.PlacementTestSupport.writeAt(&spaces[0], desc, 0, if (missing == 1) 0 else pa | 7);
        P.locks = 0; P.reads = 0; P.wakes = 0;
        var frame = std.mem.zeroes(TrapFrame);
        frame.rdi = base; frame.rsi = 123;
        try expectEqual(sc.syscall_err_invalid, Front.publicWait(h, f.owners[0], &frame));
        frame.rdi = base + 4096; frame.rsi = base; frame.rdx = 1; frame.r8 = 123;
        try expectEqual(sc.syscall_err_invalid, Front.publicWakeWait(h, f.owners[0], &frame));
        frame.rdi = base + 4096; frame.rsi = base;
        try expectEqual(0 -% sc.syscall_err_invalid, Front.publicWakeOp(P.wake, h, f.owners[0], &frame));
        frame.rdi = base; frame.rsi = base + 4096;
        try expectEqual(0 -% sc.syscall_err_invalid, Front.publicWakeOp(P.wake, h, f.owners[0], &frame));
        try expectEqual(@as(usize, 0), P.locks);
        try expectEqual(@as(usize, 0), P.reads);
        try expectEqual(@as(usize, 0), P.wakes);
        try expectEqual(pi_value, P.word.*);
    }
}
