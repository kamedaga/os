//! Internal canonical identity snapshot. No pointer or owning reference escapes.
//! The caller keeps A through comparison/registration. Public entries retain
//! their private-mode codec until the S5 ABI switch.
const std = @import("std");
const kernel = @import("../kernel.zig");
const vm = @import("user_vm.zig");
const types = @import("../state/types.zig");
const copy = @import("../user_copy.zig");
pub const FutexKey = union(enum) {
    private: struct { principal: kernel.PrincipalId, va: u64 },
    shared: struct { vmo_index: u32, generation: u32, offset_bytes: u64 },

    pub fn eql(a: FutexKey, b: FutexKey) bool {
        if (std.meta.activeTag(a) != std.meta.activeTag(b)) return false;
        return switch (a) {
            .private => |v| v.principal == b.private.principal and v.va == b.private.va,
            .shared => |v| v.vmo_index == b.shared.vmo_index and
                v.generation == b.shared.generation and v.offset_bytes == b.shared.offset_bytes,
        };
    }
    pub fn traceAddress(key: FutexKey) u64 {
        return switch (key) {
            .private => |v| v.va,
            .shared => |v| v.offset_bytes,
        };
    }
};
pub const Access = enum { key_only, wait_read, rmw_write };
pub const Error = error{ InvalidAddress, BadMapping };

pub fn resolve(state: *const kernel.KernelState, caller: kernel.PrincipalId, va: u64, explicit_private: bool, access: Access) Error!FutexKey {
    // Explicit private key-only operations retain their mapping-free path.
    if (explicit_private and access == .key_only) {
        if (va == 0 or va & 3 != 0 or !vm.validUserRange(va, 4)) return error.InvalidAddress;
        _ = std.math.add(u64, va, 4) catch return error.InvalidAddress;
        return .{ .private = .{ .principal = caller, .va = va } };
    }
    // lockAddressSpace borrows the stable AS BEFORE waiting on A and rejects
    // retirement afterwards. K-free readers never loan a directory array: the
    // VD leaf copies the canonical VmaTable pointer; table bodies are stable
    // until KernelState teardown, whose contract excludes all AS borrowers.
    // Exit/exec must acquire this same A before clearing/replacing its entries.
    if (!vm.lockAddressSpace(caller)) return error.BadMapping;
    defer vm.unlockAddressSpace(caller);
    return resolveLocked(state, caller, va, explicit_private, access);
}

pub fn resolveLocked(state: *const kernel.KernelState, caller: kernel.PrincipalId, va: u64, explicit_private: bool, access: Access) Error!FutexKey {
    vm.assertAddressSpaceHeld(caller);
    if (va == 0 or va & 3 != 0) return error.InvalidAddress;
    const end = std.math.add(u64, va, 4) catch return error.InvalidAddress;
    if (!vm.validUserRange(va, 4)) return error.InvalidAddress;
    if (explicit_private and access == .key_only) return .{ .private = .{ .principal = caller, .va = va } };
    const entry = state.vmaEntryForVaConst(caller, va) orelse return error.BadMapping;
    const vma_end = std.math.add(u64, entry.start_va, entry.size_bytes) catch return error.BadMapping;
    if (end > vma_end or !entry.prot.read or (access == .rmw_write and !entry.prot.write)) return error.BadMapping;
    const delta = va - entry.start_va;
    const offset = std.math.add(u64, entry.vmo_offset, delta) catch return error.BadMapping;
    // A retains the VMA's VMO edge. V protects kind/binding/backing while the
    // scalar identity is copied; no directory/body loan survives its unlock.
    vm.lockSharedVmObjects();
    defer vm.unlockSharedVmObjects();
    vm.assertSharedVmHeld();
    const backing = state.nativeVmoSlotConst(entry.vmo) orelse return error.BadMapping;
    if (backing.ram_cache_state == .retiring) return error.BadMapping;
    if (offset > backing.size_bytes or backing.size_bytes - offset < 4) return error.BadMapping;
    if (backing.kind != .anonymous and backing.kind != .page_view and backing.kind != .pager) return error.BadMapping;
    if (backing.kind == .page_view) {
        const parent = state.nativeVmoSlotConst(backing.backing.parent.ref) orelse return error.BadMapping;
        if (parent.kind != .anonymous or !parent.backing.parent.ref.isNull() or !parent.has_page_store) return error.BadMapping;
    }
    // Key-only WAKE accepts holes/nonresident RAM without faulting. Atomic
    // access requires an existing WB PTE; COW/page-in preparation belongs
    // outside F. Looking up a PTE here neither allocates nor waits on a pager.
    if (access != .key_only) {
        const page = vm.lookupUserFutexPageWithAddressSpaceLocked(caller, .fromInt(va & ~@as(u64, 4095)), access == .rmw_write) orelse return error.BadMapping;
        if (copy.ramCachePolicyForLockedPage(page.toInt()) != .ordinary) return error.BadMapping;
        const page_va = va & ~@as(u64, 4095);
        // A private dirty copy is authoritative even when the original VMO
        // still contains a demand-zero hole. Match the fault mapper's order;
        // accepting an unrelated resident PTE would compare a different word.
        const content = state.resolveNativeVmaContent(entry, page_va, .resolved);
        const dirty = content.ownedPaddr();
        const resolved = content.paddrOrZero() orelse return error.BadMapping;
        if (resolved == 0 or resolved != page.toInt()) return error.BadMapping;
        // A writable PTE alone cannot establish that fork's shared COW table
        // has detached. Reject unresolved COW before any atomic write.
        if (access == .rmw_write and entry.flags.private and !entry.flags.shared and
            (entry.private_zero_base or entry.flags.fork_cow or !entry.flags.anonymous) and
            (dirty == null or !state.nativeCowTableIsUnique(entry.cow_table))) return error.BadMapping;
    }
    if (explicit_private or entry.flags.private or entry.flags.fork_cow or !entry.flags.shared)
        return .{ .private = .{ .principal = caller, .va = va } };
    const logical = if (backing.logical_anchor.isNull()) entry.vmo else backing.logical_anchor;
    if (!backing.logical_anchor.isNull()) {
        const anchor = state.nativeVmoSlotConst(logical) orelse return error.BadMapping;
        if (backing.kind != .page_view or anchor.kind != .identity) return error.BadMapping;
    }
    const logical_offset = std.math.add(u64, backing.logical_origin, offset) catch return error.BadMapping;
    _ = std.math.add(u64, logical_offset, 4) catch return error.BadMapping;
    return .{ .shared = .{ .vmo_index = logical.index, .generation = logical.generation, .offset_bytes = logical_offset } };
}
