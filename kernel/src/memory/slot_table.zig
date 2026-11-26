//! Stable resource bodies and replaceable, page-sized index directories.
//! Writers are serialized by the caller (K or futex). Directory readers use
//! Leaf when they do not share that writer exclusion. A returned body pointer
//! is a loan protected by the resource exclusion or an explicit read-side
//! domain, NOT by the directory leaf after it has been released.
const std = @import("std");
const builtin = @import("builtin");
const storage = @import("owned_storage.zig");
const diagnostics = @import("../sync/lock_diagnostics.zig");

pub const Leaf = struct {
    byte: diagnostics.Byte = .{},

    pub fn lock(self: *Leaf) bool {
        var flags: u64 = 0;
        if (!builtin.is_test) asm volatile ("pushfq; pop %[flags]; cli"
            : [flags] "=r" (flags),
            :
            : .{ .memory = true });
        diagnostics.beforeAcquire(&self.byte.record, .{ .class = .slot_directory });
        while (@cmpxchgWeak(u8, &self.byte.value, 0, 1, .acquire, .monotonic) != null)
            std.atomic.spinLoopHint();
        diagnostics.acquired(&self.byte.record, .{ .class = .slot_directory });
        return flags & (1 << 9) != 0;
    }

    pub fn unlock(self: *Leaf, enable_interrupts: bool) void {
        diagnostics.releasing(&self.byte.record);
        @atomicStore(u8, &self.byte.value, 0, .release);
        if (!builtin.is_test and enable_interrupts) asm volatile ("sti" ::: .{ .memory = true });
    }
};

pub const Ref = struct {
    index: u32,
    generation: u32,
};

pub const Error = storage.Error || error{ IndexExhausted, NeedStorage, StalePreparation };
pub var test_directory_copy_bytes: if (builtin.is_test) usize else void = if (builtin.is_test) 0 else {};
pub var test_mark_search_nodes: if (builtin.is_test) usize else void = if (builtin.is_test) 0 else {};
// Host-test visit counters: bound slot selection by work done, not wall time.
pub var test_get_calls: if (builtin.is_test) usize else void = if (builtin.is_test) 0 else {};
pub var test_free_walk_nodes: if (builtin.is_test) usize else void = if (builtin.is_test) 0 else {};

const none: u64 = std.math.maxInt(u64);

pub fn SlotTable(comptime T: type) type {
    return SlotTableImpl(T, false);
}

// Private queue identities may discard empty generations. Keep this a type
// property: capability tables retain their layout and generation semantics.
pub fn PrivateSlotTable(comptime T: type) type {
    return SlotTableImpl(T, true);
}

fn SlotTableImpl(comptime T: type, comptime private_slots: bool) type {
    return struct {
        const Self = @This();
        // Small bodies share a page grant; large IPC queue bodies require
        // only their own minimum extent. Neither grows with table capacity.
        pub const block_slots = std.math.floorPowerOfTwo(usize, @max(1, 3072 / @max(@sizeOf(T), 32)));
        const block_shift = std.math.log2_int(usize, block_slots);
        const levels = (32 - block_shift + 5) / 6;
        const Body = struct { index: u32, value: T };
        const Entry = struct {
            generation: u32 = 1,
            used: bool = false,
            withdrawn: bool = false,
            marks: u8 = 0,
            exhausted: bool = false,
            next: u64 = none,
        };
        const Block = struct {
            entries: [block_slots]Entry = [_]Entry{.{}} ** block_slots,
            values: ?[*]Body = null,
            live: usize = 0,
            // Writer-only reclaim candidate link (block base index). A listed
            // block is "needs re-check", not "currently empty": it may be
            // reused or have its body retired while listed (see noteEmpty).
            empty_next: u64 = none,
            empty_listed: bool = false,
        };
        const Directory = @import("radix.zig").Directory(Block);
        const Node = Directory.Node;
        pub const max_path_copy_bytes: usize = @as(usize, levels + 1) * @sizeOf(Node);
        pub const max_chunk_allocations = levels + 3;
        fn initialValue() T {
            return switch (@typeInfo(T)) {
                .@"struct" => .{},
                else => std.mem.zeroes(T),
            };
        }
        pub const Allocation = struct { ref: Ref, value: *T };

        return_queue: ?*storage.RetiredQueue = null,
        private_prune_pending: if (private_slots) bool else void = if (private_slots) false else {},
        root: ?*Node = null,
        capacity: u64 = 0,
        live: usize = 0,
        free_head: u64 = none,
        // Head of the reclaim candidate list. Invariant (writer exclusion):
        // every block with live == 0 and values != null is listed exactly
        // once, so reclaimEmptyBodies visits candidates instead of every
        // radix block (O(capacity) per munmap/MAP_FIXED commit before).
        empty_head: u64 = none,
        directory_owner: storage.Owner = .{},
        metadata_owner: storage.Owner = .{},
        body_owner: storage.Owner = .{},

        pub const Prepared = struct {
            directory: storage.Transaction,
            metadata: storage.Transaction,
            body: storage.Transaction,
            nodes: [levels + 1]*Node = undefined,
            block: ?*Block = null,
            values: ?[*]Body = null,

            pub fn init(table: *Self, allocator: storage.Allocator) Prepared {
                return .{
                    .directory = storage.Transaction.init(&table.directory_owner, allocator),
                    .metadata = storage.Transaction.init(&table.metadata_owner, allocator),
                    .body = storage.Transaction.init(&table.body_owner, allocator),
                };
            }

            /// May run outside writer exclusion: draft memory is private;
            /// no published pointer, capacity or free list is read here.
            pub fn reserve(self: *Prepared) Error!void {
                for (&self.nodes) |*node| {
                    const memory = try self.directory.reserve(Node, 1, .stable);
                    memory[0] = .{};
                    node.* = &memory[0];
                }
                const metadata = try self.metadata.reserve(Block, 1, .stable);
                metadata[0] = .{};
                self.block = &metadata[0];
                const bodies = try self.body.reserve(Body, block_slots, .stable);
                for (bodies) |*body| body.* = .{ .index = 0, .value = initialValue() };
                self.values = bodies.ptr;
            }

            /// Writer exclusion required, outside any directory leaf. Even a
            /// failed reservation must come here so rejected returns stay owned.
            pub fn finish(self: *Prepared) void {
                if (!self.directory.finished) self.directory.rollback() catch unreachable;
                if (!self.metadata.finished) self.metadata.rollback() catch unreachable;
                if (!self.body.finished) self.body.rollback() catch unreachable;
            }

            pub fn finishDeferred(self: *Prepared, queue: *storage.RetiredQueue) void {
                if (!self.directory.finished) self.directory.rollbackDeferred(queue) catch unreachable;
                if (!self.metadata.finished) self.metadata.rollbackDeferred(queue) catch unreachable;
                if (!self.body.finished) self.body.rollbackDeferred(queue) catch unreachable;
            }
        };

        fn blockAt(self: *const Self, index: u32) ?*Block {
            if (@as(u64, index) >= self.capacity) return null;
            return Directory.get(self.root, index >> block_shift, levels);
        }

        /// Writer exclusion. Call at every transition that can make a block
        /// "live == 0 with a body": last release, body (re)attachment and new
        /// block publication. An already listed block still represents this
        /// state, so it is never pushed twice (no duplicate, no cycle).
        fn noteEmptyCandidate(self: *Self, block: *Block, index: u64) void {
            if (comptime private_slots) if (block.live == 0) { self.private_prune_pending = true; };
            if (block.live != 0 or block.values == null or block.empty_listed) return;
            block.empty_listed = true;
            block.empty_next = self.empty_head;
            self.empty_head = index & ~@as(u64, block_slots - 1);
        }

        /// Writer-only, read-only walk of the unused-index list from its head.
        /// Yields only indices that are neither used, withdrawn nor exhausted
        /// (release/commit link only such entries). The caller must not mutate
        /// this table while iterating; prepareIndex/claimIndex end the walk.
        pub const FreeIterator = struct {
            table: *const Self,
            next_index: u64,
            pub fn next(self: *FreeIterator) ?u32 {
                if (self.next_index == none) return null;
                const index: u32 = @intCast(self.next_index);
                if (builtin.is_test) test_free_walk_nodes += 1;
                const entry = &self.table.blockAt(index).?.entries[index & (block_slots - 1)];
                std.debug.assert(!entry.used and !entry.withdrawn and !entry.exhausted);
                self.next_index = entry.next;
                return index;
            }
        };
        pub fn freeIndices(self: *const Self) FreeIterator {
            return .{ .table = self, .next_index = self.free_head };
        }

        /// Caller owns writer exclusion or the directory leaf. No directory
        /// pointer escapes. Body lifetime must separately be protected through
        /// the last dereference, including before acquiring a body-level lock.
        pub fn get(self: *const Self, index: u32) ?*T {
            if (builtin.is_test) test_get_calls += 1;
            const block = self.blockAt(index) orelse return null;
            const offset = index & (block_slots - 1);
            if (!block.entries[offset].used) return null;
            return &(block.values orelse unreachable)[offset].value;
        }

        pub fn resolve(self: *const Self, ref: Ref) ?*T {
            const block = self.blockAt(ref.index) orelse return null;
            const offset = ref.index & (block_slots - 1);
            if (!block.entries[offset].used or block.entries[offset].generation != ref.generation) return null;
            return &(block.values orelse unreachable)[offset].value;
        }

        pub fn lookup(self: *const Self, index: u32, leaf: *Leaf) ?*T {
            const flags = leaf.lock();
            defer leaf.unlock(flags);
            return self.get(index);
        }
        pub fn mark(self: *Self, index: u32, mask: u8, set: bool) void {
            const entry = &self.blockAt(index).?.entries[index & (block_slots - 1)];
            if (set) entry.marks |= mask else entry.marks &= ~mask;
            if (mask & 1 == 0) return;
            // Bit 1 has a radix summary. Fixed-depth updates/search avoid the
            // linear free-FD scan on a dense 4,200-descriptor process.
            var path: [levels + 1]*Node = undefined;
            var digits: [levels]u6 = undefined;
            var node = self.root.?;
            const ordinal = index >> block_shift;
            for (0..levels) |depth| {
                path[depth] = node;
                const shift: u5 = @intCast((levels - depth - 1) * 6);
                const digit: u6 = @intCast((ordinal >> shift) & 63);
                digits[depth] = digit;
                node = node.children[digit].?;
            }
            path[levels] = node;
            const bit = @as(u64, 1) << @as(u6, @intCast(index & (block_slots - 1)));
            if (set) node.marked |= bit else node.marked &= ~bit;
            var depth: usize = levels;
            while (depth != 0) {
                depth -= 1;
                const child_bit = @as(u64, 1) << digits[depth];
                if (path[depth + 1].marked != 0) path[depth].marked |= child_bit else path[depth].marked &= ~child_bit;
            }
        }

        pub fn firstMarkedAtOrAfter(self: *const Self, minimum: u32) ?u32 {
            return searchMarked(self.root orelse return null, levels, 0, minimum);
        }
        fn searchMarked(node: *const Node, depth: usize, prefix: u64, minimum: u32) ?u32 {
            if (builtin.is_test) test_mark_search_nodes += 1;
            if (depth == 0) {
                const base = prefix << block_shift;
                if (base + block_slots <= minimum) return null;
                const offset: u6 = @intCast(if (minimum > base) minimum - base else 0);
                const bits = node.marked & (@as(u64, std.math.maxInt(u64)) << offset);
                return if (bits == 0) null else @intCast(base + @ctz(bits));
            }
            var bits = node.marked;
            while (bits != 0) {
                const digit: u6 = @intCast(@ctz(bits));
                bits &= bits - 1;
                const child_prefix = (prefix << 6) | digit;
                const shift: u6 = @intCast((depth - 1) * 6 + block_shift);
                if ((child_prefix + 1) << shift <= minimum) continue;
                if (searchMarked(node.children[digit].?, depth - 1, child_prefix, minimum)) |index| return index;
            }
            return null;
        }
        pub fn isMarked(self: *const Self, index: u32, mask: u8) bool {
            const block = self.blockAt(index) orelse return false;
            return block.entries[index & (block_slots - 1)].marks & mask != 0;
        }
        pub const MarkIterator = struct {
            base: Iterator,
            mask: u8,
            next_index: u64 = 0,
            pub fn next(self: *MarkIterator) ?u32 {
                if (self.mask == 1) {
                    while (self.next_index <= std.math.maxInt(u32)) {
                        const index = self.base.table.firstMarkedAtOrAfter(@intCast(self.next_index)) orelse return null;
                        // Advance before returning: clearing this mark cannot repeat it.
                        // A mark added at or after next_index is seen on a later call;
                        // one added behind it is outside this forward-only pass.
                        self.next_index = @as(u64, index) + 1;
                        // The old iterator skipped unused entries. A stale or
                        // premature mark must not expose a body without ownership.
                        if (self.base.table.get(index) != null) return index;
                    }
                    return null;
                }
                while (self.base.next()) |item| if (self.base.table.isMarked(item.ref.index, self.mask)) return item.ref.index;
                return null;
            }
        };
        pub fn marked(self: *const Self, mask: u8) MarkIterator {
            return .{ .base = self.iterator(), .mask = mask };
        }

        /// Host-only fault injection at the actual generation authority.
        pub fn testSaturateGeneration(self: *Self, index: u32) void {
            if (!builtin.is_test) @compileError("host generation injection only");
            const block = self.blockAt(index).?;
            block.entries[index & (block_slots - 1)].generation = std.math.maxInt(u32);
            if (@hasField(T, "generation")) block.values.?[index & (block_slots - 1)].value.generation = std.math.maxInt(u32);
        }

        pub fn isExhausted(self: *const Self, index: u32) bool {
            const block = self.blockAt(index) orelse return false;
            return block.entries[index & (block_slots - 1)].exhausted;
        }

        pub fn generation(self: *const Self, index: u32) ?u32 {
            const block = self.blockAt(index) orelse return null;
            return block.entries[index & (block_slots - 1)].generation;
        }

        /// Fast allocation never calls an allocator. NeedStorage means either
        /// a new index block or a previously returned body grant is required.
        pub fn hasPreparedFree(self: *const Self) bool {
            if (self.free_head == none) return false;
            return self.blockAt(@intCast(self.free_head)).?.values != null;
        }

        /// Count only the allocation-ready prefix: exhausted generations and
        /// reclaimed bodies cannot authorize an infallible multi-slot commit.
        pub fn preparedFreeCount(self: *const Self, limit: usize) usize {
            var index = self.free_head;
            var count: usize = 0;
            while (index != none and count < limit) {
                const block = self.blockAt(@intCast(index)).?;
                if (block.values == null) break;
                const entry = &block.entries[@as(u32, @intCast(index)) & (block_slots - 1)];
                std.debug.assert(!entry.used and !entry.exhausted);
                count += 1;
                index = entry.next;
            }
            return count;
        }

        pub fn allocatePrepared(self: *Self) Error!Allocation {
            if (self.free_head == none) return error.NeedStorage;
            const index: u32 = @intCast(self.free_head);
            const block = self.blockAt(index).?;
            const values = block.values orelse return error.NeedStorage;
            const offset = index & (block_slots - 1);
            const entry = &block.entries[offset];
            std.debug.assert(!entry.used and !entry.exhausted);
            self.free_head = entry.next;
            entry.marks = 0;
            entry.next = none;
            block.live += 1;
            self.live += 1;
            values[offset] = .{ .index = index, .value = initialValue() };
            if (comptime @typeInfo(T) == .@"struct" and @hasField(T, "generation")) values[offset].value.generation = entry.generation;
            @atomicStore(bool, &entry.used, true, .release);
            return .{ .ref = .{ .index = index, .generation = entry.generation }, .value = &values[offset].value };
        }

        pub const RetiredPath = struct { nodes: [levels + 1]?*Node = .{null} ** (levels + 1) };

        /// Writer exclusion + optional directory leaf. All fallible acquisition
        /// happened in Prepared.reserve. Copy only one bounded directory path;
        /// existing bodies and generation metadata are never copied or moved.
        pub fn commitPrepared(self: *Self, draft: *Prepared, max_index: u32) Error!RetiredPath {
            return self.commitPreparedMode(draft, max_index, false);
        }

        fn commitPreparedMode(self: *Self, draft: *Prepared, max_index: u32, append: bool) Error!RetiredPath {
            if (draft.values == null or draft.block == null) return error.InvalidState;
            if (!append and self.free_head != none) {
                const block = self.blockAt(@intCast(self.free_head)).?;
                if (block.values != null) return error.StalePreparation;
                try draft.body.commitAdditionalStable();
                @atomicStore(?[*]Body, &block.values, draft.values, .release);
                self.noteEmptyCandidate(block, self.free_head);
                return .{};
            }
            const block_base = if (private_slots)
                (firstMissingPrivateBlock(self.root, levels, 0, self.capacity / block_slots) orelse (self.capacity / block_slots)) * block_slots
            else self.capacity;
            if (block_base > max_index or block_base + block_slots - 1 > max_index)
                return error.IndexExhausted;
            var retired: RetiredPath = .{};
            const ordinal: u32 = @intCast(block_base >> block_shift);
            var old = self.root;
            for (0..levels + 1) |depth| {
                const node = draft.nodes[depth];
                retired.nodes[depth] = old;
                if (old) |previous| {
                    node.* = previous.*;
                    if (builtin.is_test) test_directory_copy_bytes += @sizeOf(Node);
                } else node.* = .{};
                if (depth == levels) {
                    node.block = draft.block;
                } else {
                    const shift: u5 = @intCast((levels - depth - 1) * 6);
                    const digit = (ordinal >> shift) & 63;
                    old = if (old) |previous| previous.children[digit] else null;
                    node.children[digit] = draft.nodes[depth + 1];
                }
            }
            const block = draft.block.?;
            @atomicStore(?[*]Body, &block.values, draft.values, .release);
            for (&block.entries, 0..) |*entry, offset| entry.next = if (offset + 1 == block_slots) self.free_head else block_base + offset + 1;
            // The owners and root are published in this same exclusion. No
            // allocator callback or recoverable failure follows the first commit.
            draft.directory.commitAdditionalStable() catch unreachable;
            draft.metadata.commitAdditionalStable() catch unreachable;
            draft.body.commitAdditionalStable() catch unreachable;
            @atomicStore(?*Node, &self.root, draft.nodes[0], .release);
            self.free_head = block_base;
            @atomicStore(u64, &self.capacity, @max(self.capacity, block_base + block_slots), .release);
            self.noteEmptyCandidate(block, block_base);
            return retired;
        }

        /// After releasing the publication leaf, still under writer exclusion.
        pub fn retirePath(self: *Self, path: RetiredPath) void {
            for (path.nodes) |node| if (node) |old| {
                self.directory_owner.retireAllocation(Node, @as([*]Node, @ptrCast(old))) catch unreachable;
            };
        }

        /// Logical removal requires the caller to have ended every body loan.
        /// Empty bodies are retired, not returned under a leaf. Their index and
        /// generation metadata survives to reject stale capabilities on reuse.
        pub fn release(self: *Self, ref: Ref) Error!void {
            const block = self.blockAt(ref.index) orelse return error.InvalidState;
            const entry = &block.entries[ref.index & (block_slots - 1)];
            if (!entry.used or entry.generation != ref.generation) return error.InvalidState;
            @atomicStore(bool, &entry.used, false, .release);
            if (entry.marks & 1 != 0) self.mark(ref.index, 1, false);
            entry.marks = 0;
            block.live -= 1;
            self.live -= 1;
            self.noteEmptyCandidate(block, ref.index);
            if (entry.generation == std.math.maxInt(u32)) {
                entry.exhausted = true;
            } else {
                @atomicStore(u32, &entry.generation, entry.generation + 1, .release);
                entry.next = self.free_head;
                self.free_head = ref.index;
            }
        }

        /// Call only after directory readers AND body borrowers are excluded.
        /// No leaf may be held while allocator callbacks run.
        pub fn reclaimEmptyBodies(self: *Self) void {
            while (self.empty_head != none) {
                const block = self.blockAt(@intCast(self.empty_head)).?;
                // Unlink and clear the flag BEFORE re-checking: a later 1->0
                // transition must be able to list this block again.
                self.empty_head = block.empty_next;
                block.empty_next = none;
                block.empty_listed = false;
                // Stale candidates (reused, or body already retired by
                // remove/finishWithdrawal) are skipped, never retired twice.
                if (block.live == 0) if (block.values) |values| {
                    @atomicStore(?[*]Body, &block.values, null, .release);
                    self.body_owner.retireAllocation(Body, values) catch unreachable;
                };
            }
            self.reclaim();
        }

        pub fn reclaim(self: *Self) void {
            for ([_]*storage.Owner{ &self.directory_owner, &self.metadata_owner, &self.body_owner }) |owner| {
                if (owner.bound_address == null and owner.published == null and owner.retired == null and owner.pending == null) continue;
                if (!private_slots) owner.retryUnpublished() catch unreachable;
                if (self.return_queue) |domain|
                    (if (private_slots) owner.transferRetiredDeferred(domain) else owner.transferRetiredAfterBorrowExclusion(domain)) catch unreachable
                else if (private_slots)
                    @panic("private slot storage requires a deferred return queue")
                else
                    owner.reclaimRetiredAfterBorrowExclusion() catch unreachable;
            }
        }

        /// Only for private slot identities, with every directory/body reader
        /// and preparation excluded. Capability tables must retain generations
        /// and cannot use this operation. F queue slots have no external IDs.
        /// Rebuild the free list while unlinking empty paths so metadata cannot
        /// retain a historical peak after its owners have drained.
        pub fn forgetEmptyPrivateBlocks(self: *Self) void {
            if (comptime !private_slots) @compileError("capability slot generations cannot be forgotten");
            if (!self.private_prune_pending) return;
            self.private_prune_pending = false;
            self.free_head = none;
            self.empty_head = none;
            var extent: u64 = 0;
            self.root = self.prunePrivateNode(self.root, levels, 0, &extent);
            self.capacity = extent;
            self.reclaim();
        }

        fn firstMissingPrivateBlock(optional: ?*Node, level: usize, base: u64, limit: u64) ?u64 {
            if (base >= limit) return null;
            const node = optional orelse return base;
            if (level == 0) return if (node.block == null) base else null;
            const span = @as(u64, 1) << @as(u6, @intCast((level - 1) * 6));
            for (node.children, 0..) |child, index| {
                const ordinal = base + index * span;
                if (ordinal >= limit) break;
                if (firstMissingPrivateBlock(child, level - 1, ordinal, limit)) |hole| return hole;
            }
            return null;
        }

        fn prunePrivateNode(self: *Self, optional: ?*Node, level: usize, ordinal: u64, extent: *u64) ?*Node {
            const node = optional orelse return null;
            var occupied = false;
            if (level == 0) {
                if (node.block) |block| {
                    block.empty_next = none;
                    block.empty_listed = false;
                    if (block.live == 0) {
                        if (block.values) |values| self.body_owner.retireAllocation(Body, values) catch unreachable;
                        self.metadata_owner.retireAllocation(Block, @as([*]Block, @ptrCast(block))) catch unreachable;
                        node.block = null;
                    } else {
                        occupied = true;
                        const base = ordinal * block_slots;
                        extent.* = @max(extent.*, base + block_slots);
                        var offset: usize = block_slots;
                        while (offset != 0) {
                            offset -= 1;
                            const entry = &block.entries[offset];
                            if (!entry.used and !entry.withdrawn and !entry.exhausted) {
                                entry.next = self.free_head;
                                self.free_head = base + offset;
                            }
                        }
                    }
                }
            } else {
                var index: usize = node.children.len;
                while (index != 0) {
                    index -= 1;
                    node.children[index] = self.prunePrivateNode(node.children[index], level - 1, ordinal * 64 + index, extent);
                    if (node.children[index] == null) node.marked &= ~(@as(u64, 1) << @intCast(index));
                    occupied = occupied or node.children[index] != null;
                }
            }
            if (occupied) return node;
            self.directory_owner.retireAllocation(Node, @as([*]Node, @ptrCast(node))) catch unreachable;
            return null;
        }

        /// Logical withdrawal requires directory exclusion and closed resource
        /// references. Callers exclude all borrowers before deinit; the optional
        /// return_queue preserves rejected grants for PMM pressure retries.
        /// Generation history reset is for whole-owner teardown only.
        pub fn retire(self: *Self) void {
            @atomicStore(?*Node, &self.root, null, .release);
            @atomicStore(u64, &self.capacity, 0, .release);
            self.live = 0;
            self.free_head = none;
            // Candidate links live in the retired block metadata.
            self.empty_head = none;
            for ([_]*storage.Owner{ &self.directory_owner, &self.metadata_owner, &self.body_owner }) |owner| {
                if (owner.bound_address == null and owner.published == null and owner.retired == null and owner.pending == null) continue;
                owner.retireAll() catch unreachable;
            }
        }

        pub fn deinit(self: *Self) void {
            self.retire();
            self.reclaim();
        }

        /// Dense/specified-index clients (VMA indices, group links) use this
        /// same directory and grant mechanism. Preparation does not publish a
        /// resource; the caller claims the index only after fallible setup.
        pub fn prepareIndex(self: *Self, index: u32, allocator: storage.Allocator) Error!void {
            while (self.capacity <= index) {
                var draft = Prepared.init(self, allocator);
                defer draft.finish();
                try draft.reserve();
                self.retirePath(try self.commitPreparedMode(&draft, std.math.maxInt(u32), true));
                self.reclaim();
            }
            const block = self.blockAt(index).?;
            if (block.entries[index & (block_slots - 1)].exhausted) return error.IndexExhausted;
            if (block.values == null) {
                // Existing generation metadata already names this block. A
                // fresh directory draft would reserve unused pages on every
                // cache-backed wait; reserve only the missing body.
                var body = storage.Transaction.init(&self.body_owner, allocator);
                defer if (!body.finished) body.rollback() catch unreachable;
                const values = try body.reserve(Body, block_slots, .stable);
                for (values) |*value| value.* = .{ .index = 0, .value = initialValue() };
                try body.commitAdditionalStable();
                @atomicStore(?[*]Body, &block.values, values.ptr, .release);
                self.noteEmptyCandidate(block, index);
            }
        }

        pub fn claimIndex(self: *Self, index: u32) Error!*T {
            const block = self.blockAt(index) orelse return error.NeedStorage;
            const values = block.values orelse return error.NeedStorage;
            const offset = index & (block_slots - 1);
            const entry = &block.entries[offset];
            if (entry.withdrawn) return error.InvalidState;
            if (entry.used) return &values[offset].value;
            if (entry.exhausted) return error.IndexExhausted;
            var link = &self.free_head;
            while (link.* != none and link.* != index) {
                const at: u32 = @intCast(link.*);
                link = &self.blockAt(at).?.entries[at & (block_slots - 1)].next;
            }
            if (link.* == none) return error.InvalidState;
            link.* = entry.next;
            entry.next = none;
            entry.marks = 0;
            block.live += 1;
            self.live += 1;
            values[offset] = .{ .index = index, .value = initialValue() };
            if (comptime @typeInfo(T) == .@"struct" and @hasField(T, "generation")) values[offset].value.generation = entry.generation;
            @atomicStore(bool, &entry.used, true, .release);
            return &values[offset].value;
        }

        pub fn prepareFree(self: *Self, allocator: storage.Allocator) Error!u32 {
            if (self.free_head == none) {
                if (self.capacity > std.math.maxInt(u32)) return error.IndexExhausted;
                const index: u32 = @intCast(self.capacity);
                try self.prepareIndex(index, allocator);
                return index;
            }
            const index: u32 = @intCast(self.free_head);
            try self.prepareIndex(index, allocator);
            return index;
        }

        pub fn indexOf(value: *const T) u32 {
            const body: *const Body = @fieldParentPtr("value", value);
            return body.index;
        }

        pub fn allocate(self: *Self, allocator: storage.Allocator, leaf: ?*Leaf, max_index: u32) Error!Allocation {
            const flags = if (leaf) |l| l.lock() else false;
            const fast = self.allocatePrepared();
            if (leaf) |l| l.unlock(flags);
            if (fast) |value| return value else |err| if (err != error.NeedStorage) return err;
            // With no directory leaf the caller holds writer exclusion across
            // preparation, so an existing empty body can be restored directly.
            if (leaf == null and self.free_head != none) {
                try self.prepareIndex(@intCast(self.free_head), allocator);
                return self.allocatePrepared();
            }
            return self.growAndAllocate(allocator, leaf, max_index);
        }

        // Keep allocation/rollback/reclamation out of the ordinary free-slot
        // path; it also makes the no-growth IRQ contract visible in codegen.
        noinline fn growAndAllocate(self: *Self, allocator: storage.Allocator, leaf: ?*Leaf, max_index: u32) Error!Allocation {
            var draft = Prepared.init(self, allocator);
            defer draft.finish();
            try draft.reserve();
            const publish_flags = if (leaf) |l| l.lock() else false;
            const path = self.commitPrepared(&draft, max_index) catch |err| {
                if (leaf) |l| l.unlock(publish_flags);
                return err;
            };
            const value = self.allocatePrepared() catch unreachable;
            if (leaf) |l| l.unlock(publish_flags);
            self.retirePath(path);
            self.reclaim();
            return value;
        }

        /// End visibility and advance the generation without discarding warm
        /// storage. The caller owns the retained capacity and must reclaim it
        /// under pressure or at teardown after excluding all body borrowers.
        pub fn removeRetainingCapacity(self: *Self, value: *T) void {
            const index = indexOf(value);
            self.release(.{ .index = index, .generation = self.blockAt(index).?.entries[index & (block_slots - 1)].generation }) catch unreachable;
        }

        /// Withdraw visibility under the reader leaf, but quarantine the
        /// index and count the body as occupied until external guards/pins end.
        /// Ordinary pressure reclamation must never return quarantined bodies.
        pub fn withdraw(self: *Self, value: *T, leaf: ?*Leaf) void {
            const flags = if (leaf) |l| l.lock() else false;
            defer if (leaf) |l| l.unlock(flags);
            const index = indexOf(value);
            const entry = &self.blockAt(index).?.entries[index & (block_slots - 1)];
            std.debug.assert(entry.used and !entry.withdrawn);
            @atomicStore(bool, &entry.used, false, .release);
            entry.withdrawn = true;
            if (entry.marks & 1 != 0) self.mark(index, 1, false);
            entry.marks = 0;
            self.live -= 1;
        }

        /// Writer-only, AFTER withdrawal and external quiescence/live-pin
        /// exclusion. Only here can this generation's storage be reused.
        pub fn finishWithdrawal(self: *Self, value: *T, leaf: ?*Leaf) void {
            const index = indexOf(value);
            const flags = if (leaf) |l| l.lock() else false;
            const block = self.blockAt(index).?;
            const entry = &block.entries[index & (block_slots - 1)];
            std.debug.assert(!entry.used and entry.withdrawn);
            entry.withdrawn = false;
            @atomicStore(bool, &entry.used, true, .release);
            self.live += 1;
            self.release(.{ .index = index, .generation = entry.generation }) catch unreachable;
            const empty = if (block.live == 0) block.values else null;
            if (empty != null) @atomicStore(?[*]Body, &block.values, null, .release);
            if (leaf) |l| l.unlock(flags);
            if (empty) |values| self.body_owner.retireAllocation(Body, values) catch unreachable;
            self.reclaim();
        }

        /// The caller has ended all body loans under its resource exclusion.
        /// Remove visibility under the leaf, then retire/return outside it.
        pub fn remove(self: *Self, value: *T, leaf: ?*Leaf) void {
            const index = indexOf(value);
            const flags = if (leaf) |l| l.lock() else false;
            const block = self.blockAt(index).?;
            self.release(.{ .index = index, .generation = block.entries[index & (block_slots - 1)].generation }) catch unreachable;
            const empty = if (block.live == 0) block.values else null;
            if (empty != null) @atomicStore(?[*]Body, &block.values, null, .release);
            if (leaf) |l| l.unlock(flags);
            if (empty) |values| self.body_owner.retireAllocation(Body, values) catch unreachable;
            self.reclaim();
        }

        /// Exec transfers the whole table under both AS locks. No resource
        /// body or address-bound Owner is copied, and no allocation can fail
        /// after the old address space has been withdrawn.
        pub fn takeFrom(self: *Self, source: *Self) void {
            std.debug.assert(self != source and self.live == 0);
            self.deinit();
            self.directory_owner.takePublished(&source.directory_owner) catch unreachable;
            self.metadata_owner.takePublished(&source.metadata_owner) catch unreachable;
            self.body_owner.takePublished(&source.body_owner) catch unreachable;
            self.root = source.root;
            self.capacity = source.capacity;
            self.live = source.live;
            self.free_head = source.free_head;
            // Block links move with the block metadata itself.
            self.empty_head = source.empty_head;
            source.root = null;
            source.capacity = 0;
            source.live = 0;
            source.free_head = none;
            source.empty_head = none;
        }

        pub fn deinitInto(self: *Self, owner: *storage.Owner) void {
            self.deinit();
            inline for (.{ &self.directory_owner, &self.metadata_owner, &self.body_owner }) |child|
                child.transferUnreturned(owner) catch unreachable;
        }

        pub const Iterator = struct {
            table: *const Self,
            next_index: u64 = 0,
            leaf: ?*Leaf = null,
            pub fn next(self: *Iterator) ?Allocation {
                while (true) {
                    const flags = if (self.leaf) |l| l.lock() else false;
                    if (self.next_index >= self.table.capacity) {
                        if (self.leaf) |l| l.unlock(flags);
                        return null;
                    }
                    const index: u32 = @intCast(self.next_index);
                    self.next_index += 1;
                    const value = self.table.get(index);
                    const gen = if (value != null) self.table.generation(index).? else 0;
                    if (self.leaf) |l| l.unlock(flags);
                    if (value) |ptr| return .{ .ref = .{ .index = index, .generation = gen }, .value = ptr };
                }
            }
        };

        pub fn iteratorLocked(self: *const Self, leaf: *Leaf) Iterator {
            return .{ .table = self, .leaf = leaf };
        }
        pub fn iterator(self: *const Self) Iterator {
            return .{ .table = self };
        }
    };
}

const TestBackend = struct {
    grants: std.ArrayList(?storage.MappedExtent) = .empty,
    calls: usize = 0,
    fail_at: usize = 0,
    reject_returns: bool = false,
    returned: usize = 0,
    largest: usize = 0,

    fn interface(self: *TestBackend) storage.Allocator {
        return .{ .context = self, .acquire = acquire, .release = release };
    }
    fn acquire(context: *anyopaque, pages: usize) ?storage.MappedExtent {
        const self: *TestBackend = @ptrCast(@alignCast(context));
        self.calls += 1;
        self.largest = @max(self.largest, pages);
        if (self.calls == self.fail_at) return null;
        const bytes = std.testing.allocator.alignedAlloc(u8, .fromByteUnits(4096), pages * 4096) catch return null;
        const mapped: storage.MappedExtent = .{
            .allocation = .{ .physical = .fromInt((self.grants.items.len + 1) * 0x100000), .pages = pages, .region_id = 117 },
            .bytes = bytes,
        };
        self.grants.append(std.testing.allocator, mapped) catch {
            std.testing.allocator.free(bytes);
            return null;
        };
        return mapped;
    }
    fn release(context: *anyopaque, grant: storage.PhysicalExtent) bool {
        const self: *TestBackend = @ptrCast(@alignCast(context));
        if (self.reject_returns) return false;
        const index = grant.physical.toInt() / 0x100000 - 1;
        const mapped = self.grants.items[index].?;
        std.debug.assert(std.meta.eql(mapped.allocation, grant));
        @memset(mapped.bytes, 0xa5);
        std.testing.allocator.free(mapped.bytes);
        self.grants.items[index] = null;
        self.returned += 1;
        return true;
    }
    fn active(self: *TestBackend) usize {
        var n: usize = 0;
        for (self.grants.items) |grant| if (grant != null) {
            n += 1;
        };
        return n;
    }
    fn deinit(self: *TestBackend) void {
        for (self.grants.items) |grant| if (grant) |g| std.testing.allocator.free(g.bytes);
        self.grants.deinit(std.testing.allocator);
    }
};

fn testAllocate(table: anytype, backend: *TestBackend) !@TypeOf(table.*).Allocation {
    return table.allocatePrepared() catch |err| switch (err) {
        error.NeedStorage => blk: {
            var draft = @TypeOf(table.*).Prepared.init(table, backend.interface());
            defer draft.finish();
            try draft.reserve();
            const retired = try table.commitPrepared(&draft, std.math.maxInt(u32));
            table.retirePath(retired);
            table.reclaim();
            break :blk try table.allocatePrepared();
        },
        else => return err,
    };
}

test "bit-one marked iterator visits sparse marks and advances across mutation" {
    var backend = TestBackend{};
    defer backend.deinit();
    var table = SlotTable(u64){};
    defer table.deinit();
    for (0..4096) |_| _ = try testAllocate(&table, &backend);
    table.mark(100, 1, true);
    table.mark(3000, 1, true);
    test_mark_search_nodes = 0;
    var marks = table.marked(1);
    try std.testing.expectEqual(@as(?u32, 100), marks.next());
    table.mark(100, 1, false);
    table.mark(50, 1, true); // Behind the cursor: never revisit it.
    table.mark(2000, 1, true); // Ahead of the cursor: seen next.
    try std.testing.expectEqual(@as(?u32, 2000), marks.next());
    table.mark(3000, 1, false); // Clearing the next mark removes it.
    try std.testing.expectEqual(@as(?u32, null), marks.next());
    try std.testing.expect(test_mark_search_nodes <= 3 * (SlotTable(u64).levels + 2));
    try table.release(.{ .index = 3800, .generation = 1 });
    table.mark(3800, 1, true); // Unused marked metadata is not a live body.
    var live_only = table.marked(1);
    try std.testing.expectEqual(@as(?u32, 50), live_only.next());
    try std.testing.expectEqual(@as(?u32, 2000), live_only.next());
    try std.testing.expectEqual(@as(?u32, null), live_only.next());
    // Masks without an exact summary retain their union semantics.
    table.mark(3500, 2, true);
    var other = table.marked(3);
    try std.testing.expectEqual(@as(?u32, 50), other.next());
    try std.testing.expectEqual(@as(?u32, 2000), other.next());
    try std.testing.expectEqual(@as(?u32, 3500), other.next());
}

test "slot table exceeds former VMO limit with stable bodies bounded grants and stale rejection" {
    var backend = TestBackend{};
    defer backend.deinit();
    var table = SlotTable(u64){};
    defer table.deinit();
    const first = try testAllocate(&table, &backend);
    first.value.* = 0x12345678;
    for (1..32769) |i| {
        const added = try testAllocate(&table, &backend);
        try std.testing.expectEqual(i, added.ref.index);
        added.value.* = i;
    }
    try std.testing.expect(table.resolve(first.ref).? == first.value);
    try std.testing.expectEqual(@as(u64, 0x12345678), first.value.*);
    try std.testing.expectEqual(@as(usize, 1), backend.largest);
    var iter = table.iterator();
    while (iter.next()) |entry| try table.release(entry.ref);
    table.reclaimEmptyBodies();
    try std.testing.expect(table.resolve(first.ref) == null);
    const reused = try testAllocate(&table, &backend);
    try std.testing.expectEqual(@as(u32, 32768), reused.ref.index);
    try std.testing.expectEqual(@as(u32, 2), reused.ref.generation);
    try table.release(reused.ref);
    table.deinit();
    try std.testing.expectEqual(@as(usize, 0), backend.active());
}

test "slot table rolls back every growth allocation and retries rejected original grants" {
    const Table = SlotTable(u64);
    for (1..Table.levels + 4) |failure| {
        var backend = TestBackend{ .fail_at = failure, .reject_returns = true };
        defer backend.deinit();
        var table = Table{};
        var draft = Table.Prepared.init(&table, backend.interface());
        try std.testing.expectError(error.OutOfMemory, draft.reserve());
        draft.finish();
        try std.testing.expectEqual(@as(u64, 0), table.capacity);
        backend.reject_returns = false;
        table.reclaim();
        try std.testing.expectEqual(@as(usize, 0), backend.active());
        table.deinit();
    }
}

test "slot table stale preparation cannot replace a concurrent publication" {
    var backend = TestBackend{};
    defer backend.deinit();
    var table = SlotTable(u64){};
    defer table.deinit();
    var a = @TypeOf(table).Prepared.init(&table, backend.interface());
    defer a.finish();
    var b = @TypeOf(table).Prepared.init(&table, backend.interface());
    defer b.finish();
    try a.reserve();
    try b.reserve();
    table.retirePath(try table.commitPrepared(&a, std.math.maxInt(u32)));
    try std.testing.expectError(error.StalePreparation, table.commitPrepared(&b, std.math.maxInt(u32)));
    const value = try table.allocatePrepared();
    try std.testing.expectEqual(@as(u32, 0), value.ref.index);
}

test "slot table generation exhaustion retires the index rather than wrapping" {
    var backend = TestBackend{};
    defer backend.deinit();
    var table = SlotTable(u64){};
    defer table.deinit();
    const old = try testAllocate(&table, &backend);
    table.blockAt(old.ref.index).?.entries[0].generation = std.math.maxInt(u32);
    try table.release(.{ .index = old.ref.index, .generation = std.math.maxInt(u32) });
    try std.testing.expectEqual(@as(usize, 63), table.preparedFreeCount(64));
    const next = try testAllocate(&table, &backend);
    try std.testing.expect(next.ref.index != old.ref.index);
    try std.testing.expect(table.resolve(old.ref) == null);
    try std.testing.expectError(error.IndexExhausted, table.prepareIndex(old.ref.index, backend.interface()));
}

var host_context: u8 = 0;
/// Logical kernel fixtures have no identity-mapped PMM. These grants use the
/// host page allocator; storage ownership/rejected returns are tested above
/// with an independently addressed, leak-checking allocator instead.
pub fn hostTestAllocator() storage.Allocator {
    if (!builtin.is_test) @compileError("host allocator is test-only");
    return .{ .context = &host_context, .acquire = hostAcquire, .release = hostRelease };
}
fn hostAcquire(_: *anyopaque, pages: usize) ?storage.MappedExtent {
    const bytes = std.heap.page_allocator.alignedAlloc(u8, .fromByteUnits(4096), pages * 4096) catch return null;
    return .{ .allocation = .{ .physical = .fromInt(@intFromPtr(bytes.ptr)), .pages = pages, .region_id = 0 }, .bytes = bytes };
}
fn hostRelease(_: *anyopaque, grant: storage.PhysicalExtent) bool {
    const bytes: [*]align(4096) u8 = @ptrFromInt(grant.physical.toInt());
    std.heap.page_allocator.free(bytes[0 .. grant.pages * 4096]);
    return true;
}

test "slot table sparse claims preserve holes and exec transfers stable bodies" {
    var backend = TestBackend{};
    defer backend.deinit();
    var source = SlotTable(u64){};
    defer source.deinit();
    var destination = SlotTable(u64){};
    defer destination.deinit();
    try source.prepareIndex(8192, backend.interface());
    const body = try source.claimIndex(8192);
    body.* = 77;
    const generation_value = source.generation(8192).?;
    destination.takeFrom(&source);
    try std.testing.expect(source.root == null and source.live == 0);
    try std.testing.expectEqual(body, destination.resolve(.{ .index = 8192, .generation = generation_value }).?);
    try std.testing.expectEqual(@as(u64, 77), body.*);
    const hole = try destination.allocate(backend.interface(), null, std.math.maxInt(u32));
    try std.testing.expect(hole.ref.index != 8192);
}

test "nested table rejected returns remain owned after parent body retirement" {
    var backend = TestBackend{};
    defer backend.deinit();
    const Child = SlotTable(u64);
    var parent = SlotTable(struct { child: Child = .{} }){};
    const entry = try parent.allocate(backend.interface(), null, std.math.maxInt(u32));
    _ = try entry.value.child.allocate(backend.interface(), null, std.math.maxInt(u32));
    backend.reject_returns = true;
    entry.value.child.deinitInto(&parent.body_owner);
    parent.remove(entry.value, null);
    try std.testing.expect(backend.active() != 0);
    backend.reject_returns = false;
    parent.deinit();
    try std.testing.expectEqual(@as(usize, 0), backend.active());
}

test "outside writer readers keep stable bodies while directories grow and retire" {
    var backend = TestBackend{};
    defer backend.deinit();
    const Table = SlotTable(u64);
    var table = Table{};
    defer table.deinit();
    var leaf = Leaf{};
    const first = try table.allocate(backend.interface(), &leaf, std.math.maxInt(u32));
    first.value.* = 123;
    const Reader = struct {
        table: *Table,
        leaf: *Leaf,
        reference: Ref,
        value: *u64,
        stop: bool = false,
        reads: usize = 0,
        fn run(self: *@This()) void {
            while (!@atomicLoad(bool, &self.stop, .acquire)) {
                const flags = self.leaf.lock();
                const body = self.table.resolve(self.reference).?;
                self.leaf.unlock(flags);
                // The writer retains this resource until the reader joins,
                // just as AS/shared VM protects a VMO loan after lookup.
                std.debug.assert(body == self.value and body.* == 123);
                _ = @atomicRmw(usize, &self.reads, .Add, 1, .monotonic);
            }
        }
    };
    var reader = Reader{ .table = &table, .leaf = &leaf, .reference = first.ref, .value = first.value };
    const thread = try std.Thread.spawn(.{}, Reader.run, .{&reader});
    defer {
        @atomicStore(bool, &reader.stop, true, .release);
        thread.join();
    }
    while (@atomicLoad(usize, &reader.reads, .monotonic) == 0) std.atomic.spinLoopHint();
    for (0..4097) |_| _ = try table.allocate(backend.interface(), &leaf, std.math.maxInt(u32));
    try std.testing.expectEqual(first.value, table.resolve(first.ref).?);
}

// Full-scan oracle for the reclaim candidate list: no cycle, aligned in-range
// bases, flag == reachability, no duplicate, and every block with live == 0
// and a body is listed. Stale listed blocks (reused/retired) are allowed.
fn expectEmptyCandidateInvariant(table: anytype) !void {
    const T = @TypeOf(table.*);
    var reached: usize = 0;
    var cursor = table.empty_head;
    while (cursor != none) {
        try std.testing.expect(cursor % T.block_slots == 0 and cursor < table.capacity);
        const block = table.blockAt(@intCast(cursor)).?;
        try std.testing.expect(block.empty_listed);
        reached += 1;
        try std.testing.expect(reached <= table.capacity / T.block_slots);
        cursor = block.empty_next;
    }
    var listed: usize = 0;
    var base: u64 = 0;
    while (base < table.capacity) : (base += T.block_slots) {
        const block = table.blockAt(@intCast(base)).?;
        if (block.empty_listed) listed += 1 else try std.testing.expect(block.empty_next == none);
        if (block.live == 0 and block.values != null) try std.testing.expect(block.empty_listed);
    }
    try std.testing.expectEqual(listed, reached);
}

fn expectReclaimMatchesFullScan(table: anytype) !void {
    const T = @TypeOf(table.*);
    var expected: [64]bool = @splat(false);
    var kept: [64]bool = @splat(false);
    var base: u64 = 0;
    while (base < table.capacity) : (base += T.block_slots) {
        const block = table.blockAt(@intCast(base)).?;
        const ordinal: usize = @intCast(base / T.block_slots);
        expected[ordinal] = block.live == 0 and block.values != null;
        kept[ordinal] = block.live != 0 and block.values != null;
    }
    table.reclaimEmptyBodies();
    base = 0;
    while (base < table.capacity) : (base += T.block_slots) {
        const block = table.blockAt(@intCast(base)).?;
        const ordinal: usize = @intCast(base / T.block_slots);
        if (expected[ordinal]) try std.testing.expect(block.values == null);
        if (kept[ordinal]) try std.testing.expect(block.values != null);
        try std.testing.expect(!block.empty_listed and block.empty_next == none);
    }
    try std.testing.expectEqual(none, table.empty_head);
}

test "reclaim candidates cover every empty body transition and match the full scan" {
    var backend = TestBackend{};
    defer backend.deinit();
    const Table = SlotTable(u64);
    var table = Table{};
    defer table.deinit();
    const slots = Table.block_slots;
    // New block publication (append) leaves an empty body: it must be listed.
    try table.prepareIndex(0, backend.interface());
    try expectEmptyCandidateInvariant(&table);
    try expectReclaimMatchesFullScan(&table);
    // Body re-attachment by prepareIndex on an empty block.
    try table.prepareIndex(3, backend.interface());
    try expectEmptyCandidateInvariant(&table);
    const a = try table.claimIndex(3);
    try expectEmptyCandidateInvariant(&table);
    // Last release (via removeRetainingCapacity) lists the block again.
    table.removeRetainingCapacity(a);
    try expectEmptyCandidateInvariant(&table);
    // A listed block reused before reclaim becomes a stale candidate.
    const b = try table.allocate(backend.interface(), null, std.math.maxInt(u32));
    try expectEmptyCandidateInvariant(&table);
    try expectReclaimMatchesFullScan(&table);
    try std.testing.expect(table.blockAt(b.ref.index).?.values != null);
    // remove retires the body itself; the stale node must not double retire.
    table.remove(b.value, null);
    try expectEmptyCandidateInvariant(&table);
    try expectReclaimMatchesFullScan(&table);
    // commitPreparedMode's existing-block branch re-attaches a body (live 0).
    const c = try table.allocate(backend.interface(), null, std.math.maxInt(u32));
    try expectEmptyCandidateInvariant(&table);
    // withdraw keeps block live; finishWithdrawal releases and retires.
    table.withdraw(c.value, null);
    try expectEmptyCandidateInvariant(&table);
    table.finishWithdrawal(c.value, null);
    try expectEmptyCandidateInvariant(&table);
    try expectReclaimMatchesFullScan(&table);

    // Pseudo-random sequence over several blocks against the full-scan oracle.
    var prng = std.Random.DefaultPrng.init(0x5107);
    const random = prng.random();
    var held: [256]?*u64 = @splat(null);
    for (0..4000) |_| {
        const slot = random.uintLessThan(usize, held.len);
        switch (random.uintLessThan(u8, 6)) {
            0, 1 => if (held[slot] == null) {
                held[slot] = (try table.allocate(backend.interface(), null, std.math.maxInt(u32))).value;
            },
            2 => if (held[slot]) |value| {
                table.removeRetainingCapacity(value);
                held[slot] = null;
            },
            3 => if (held[slot]) |value| {
                table.remove(value, null);
                held[slot] = null;
            },
            4 => {
                const index: u32 = @intCast(random.uintLessThan(usize, 4 * slots));
                if (table.get(index) == null) {
                    try table.prepareIndex(index, backend.interface());
                    if (random.boolean()) {
                        var free_slot: ?usize = null;
                        for (held, 0..) |item, i| if (item == null) {
                            free_slot = i;
                            break;
                        };
                        if (free_slot) |i| held[i] = try table.claimIndex(index);
                    }
                }
            },
            else => try expectReclaimMatchesFullScan(&table),
        }
        try expectEmptyCandidateInvariant(&table);
    }
    // Exec transfer moves candidate links; the source keeps none.
    var destination = Table{};
    defer destination.deinit();
    try destination.prepareIndex(0, backend.interface());
    destination.reclaimEmptyBodies();
    for (&held) |*item| if (item.*) |value| {
        table.removeRetainingCapacity(value);
        item.* = null;
    };
    destination.takeFrom(&table);
    try std.testing.expectEqual(none, table.empty_head);
    try expectEmptyCandidateInvariant(&destination);
    try expectReclaimMatchesFullScan(&destination);
    // Direct commitPrepared (futex/PI callers) re-attaching a body to an
    // empty free-head block without allocating from it must list the block.
    const direct = try destination.allocate(backend.interface(), null, std.math.maxInt(u32));
    destination.remove(direct.value, null);
    try std.testing.expect(destination.blockAt(@intCast(destination.free_head)).?.values == null);
    destination.reclaimEmptyBodies();
    var draft = Table.Prepared.init(&destination, backend.interface());
    defer draft.finish();
    try draft.reserve();
    destination.retirePath(try destination.commitPrepared(&draft, std.math.maxInt(u32)));
    try std.testing.expect(destination.blockAt(@intCast(destination.free_head)).?.values != null);
    try expectEmptyCandidateInvariant(&destination);
    // retire with a listed candidate leaves no head into retired metadata.
    try std.testing.expect(destination.empty_head != none);
    destination.retire();
    try std.testing.expectEqual(none, destination.empty_head);
}

test "free index iterator walks only unused indices from the head without mutation" {
    var backend = TestBackend{};
    defer backend.deinit();
    var table = SlotTable(u64){};
    defer table.deinit();
    const first = try table.allocate(backend.interface(), null, std.math.maxInt(u32));
    const second = try table.allocate(backend.interface(), null, std.math.maxInt(u32));
    table.removeRetainingCapacity(first.value);
    var it = table.freeIndices();
    try std.testing.expectEqual(first.ref.index, it.next().?);
    var count: usize = 1;
    while (it.next()) |index| {
        try std.testing.expect(index != second.ref.index and table.get(index) == null);
        count += 1;
    }
    try std.testing.expectEqual(@as(usize, @TypeOf(table).block_slots - 1), count);
    // Withdrawn indices are not unused: they never appear.
    table.withdraw(second.value, null);
    var again = table.freeIndices();
    while (again.next()) |index| try std.testing.expect(index != second.ref.index);
    table.finishWithdrawal(second.value, null);
}

test "futex S3 private slot census prunes historical paths and reuses low holes" {
    const T = PrivateSlotTable(u64);
    var backend = TestBackend{};
    defer backend.deinit();
    var queue = storage.RetiredQueue{};
    var table: T = .{ .return_queue = &queue };
    defer { table.deinit(); _ = queue.reclaim(); }
    var refs: [1024]Ref = undefined;
    for (&refs) |*ref| {
        const allocation = try table.allocate(backend.interface(), null, std.math.maxInt(u32));
        ref.* = allocation.ref;
        allocation.value.* = allocation.ref.index;
    }
    for (refs[0..1000]) |ref| try table.release(ref);
    table.forgetEmptyPrivateBlocks();
    _ = queue.reclaim();
    try std.testing.expect(backend.active() <= T.levels + 3);
    const root = table.root.?;
    const Count = struct {
        fn nodes(node: *T.Node) usize {
            var result: usize = 1;
            for (node.children) |child| if (child) |next| { result += nodes(next); };
            return result;
        }
    };
    // One live block requires at most the finite radix height, regardless of
    // the former 1024-owner peak. No old path may remain solely for history.
    try std.testing.expect(Count.nodes(root) <= T.levels + 1);
    for (refs[1000..]) |ref| try std.testing.expectEqual(@as(u64, ref.index), table.resolve(ref).?.*);
    var extra: [128]Ref = undefined;
    var smallest: u32 = std.math.maxInt(u32);
    for (&extra) |*ref| {
        const allocation = try table.allocate(backend.interface(), null, std.math.maxInt(u32));
        ref.* = allocation.ref;
        smallest = @min(smallest, ref.index);
    }
    try std.testing.expect(smallest < T.block_slots);
    for (extra) |ref| try table.release(ref);
    for (refs[1000..]) |ref| try table.release(ref);
    table.forgetEmptyPrivateBlocks();
    _ = queue.reclaim();
    try std.testing.expectEqual(@as(usize, 0), backend.active());
    try std.testing.expectEqual(@as(u64, 0), table.capacity);
    try std.testing.expect(table.root == null);
    try std.testing.expectEqual(@as(usize, 0), table.live);
}

test "futex S3 private queue removal defers allocator callbacks through metadata pruning" {
    var backend = TestBackend{};
    defer backend.deinit();
    var queue = storage.RetiredQueue{};
    var table: PrivateSlotTable(u64) = .{ .return_queue = &queue };
    defer { table.deinit(); _ = queue.reclaim(); }
    const item = try table.allocate(backend.interface(), null, std.math.maxInt(u32));
    _ = queue.reclaim();
    const before = backend.returned;
    table.remove(item.value, null);
    try std.testing.expectEqual(before, backend.returned);
    table.forgetEmptyPrivateBlocks();
    try std.testing.expectEqual(before, backend.returned);
    try std.testing.expect(backend.active() > 0);
    _ = queue.reclaim();
    try std.testing.expectEqual(@as(usize, 0), backend.active());
}
