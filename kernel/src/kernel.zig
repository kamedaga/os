pub const ReferenceIndex = @import("memory/reference_index.zig");
pub const ReferenceCheck = @import("state/reference_check.zig");
const slot_storage = @import("memory/slot_table.zig");
/// Host tests read SlotTable visit counters through this alias.
pub const slot_table_for_test = if (@import("builtin").is_test) slot_storage else struct {};
const lock_diagnostics = @import("sync/lock_diagnostics.zig");
const std = @import("std");

pub const acpi_dmar = @import("acpi_dmar.zig");
pub const vtd_tables = @import("vtd_tables.zig");
pub const iommu = @import("iommu.zig");
pub const boot_resource_pages = @import("boot/resource_pages.zig");

pub const types = @import("state/types.zig");
const memory_state = @import("state/memory.zig");
const process_state = @import("state/process.zig");
const fd_state = @import("state/fd.zig");
pub const persistent_wait = @import("state/persistent_wait.zig");
const vmo_state = @import("state/vmo.zig");
pub const page_view_dirty = @import("state/page_view_dirty.zig");
const vma_state = @import("state/vma.zig");
pub const anonymous_discard = @import("state/discard.zig");
pub const discard_pages = @import("memory/discard_pages.zig");
const pipe_state = @import("state/pipe.zig");
const ipc_state = @import("state/ipc.zig");
const pager_state = @import("state/pager.zig");

pub const capsule = types.capsule;
pub const initial_process_count = types.initial_process_count;
pub const initial_process_capacity = types.initial_process_capacity;
pub const process_count = types.process_count;
pub const process_principal_value_count = types.process_principal_value_count;
pub const initial_thread_capacity = types.initial_thread_capacity;
pub const thread_id_value_count = types.thread_id_value_count;
pub const device_principal_raw = types.device_principal_raw;
pub const PrincipalRaw = types.PrincipalRaw;
pub const PrincipalId = types.PrincipalId;
pub const CapsuleKind = types.CapsuleKind;
pub const CapsuleRights = types.CapsuleRights;
pub const CapsuleMetadata = types.CapsuleMetadata;
pub const CapsuleSnapshot = types.CapsuleSnapshot;
pub const CapsuleDmaDirection = types.CapsuleDmaDirection;
pub const CapsuleIrqKind = types.CapsuleIrqKind;
pub const MapProt = types.MapProt;
pub const ProcessDescriptor = types.ProcessDescriptor;
pub const ProcessStatus = types.ProcessStatus;
pub const DebugProcessLifecycleReason = types.DebugProcessLifecycleReason;
pub const KernelError = types.KernelError;
pub const DmaDeviceId = types.DmaDeviceId;
pub const invalid_dma_device_id = types.invalid_dma_device_id;
pub const Fd = types.Fd;
pub const fd_table_entries = types.fd_table_entries;
pub const fd_number_capacity = types.fd_number_capacity;
pub const pipe_buffer_bytes = types.pipe_buffer_bytes;
pub const fd_known_flags_mask = types.fd_known_flags_mask;
pub const fd_known_rights_mask = types.fd_known_rights_mask;
pub const FdFlags = types.FdFlags;
pub const FdRights = types.FdRights;
pub const KernelObjectKind = types.KernelObjectKind;
pub const TaskObjectState = types.TaskObjectState;
pub const ProcessObject = types.ProcessObject;
pub const ThreadObject = types.ThreadObject;
pub const DeviceObject = types.DeviceObject;
pub const PlatformDeviceObject = types.PlatformDeviceObject;
pub const IrqSource = types.IrqSource;
pub const MmioRegionObject = types.MmioRegionObject;
pub const DmaBufferObject = types.DmaBufferObject;
pub const DmaMappingObject = types.DmaMappingObject;
pub const IrqObject = types.IrqObject;
pub const IrqPublishSlot = types.IrqPublishSlot;
pub const TimerObject = types.TimerObject;
pub const TimerFdState = types.TimerFdState;
pub const SerialObject = types.SerialObject;
pub const PipeRef = types.PipeRef;
pub const PipeEndpointObject = types.PipeEndpointObject;
pub const PipePair = types.PipePair;
pub const PipeIoError = types.PipeIoError;
pub const KernelObjectRef = types.KernelObjectRef;
pub const KernelObjectPayload = types.KernelObjectPayload;
pub const KernelObjectSlot = types.KernelObjectSlot;
pub const FdEntry = types.FdEntry;
pub const FdInfo = types.FdInfo;
pub const FdTable = types.FdTable;
pub const FdTransferMode = types.FdTransferMode;
pub const max_ipc_queue_messages = types.max_ipc_queue_messages;
pub const max_ipc_message_fds = types.max_ipc_message_fds;
pub const IpcEndpointRef = types.IpcEndpointRef;
pub const IpcChannelRef = types.IpcChannelRef;
pub const IpcChannelHandle = types.IpcChannelHandle;
pub const IpcReplyRef = types.IpcReplyRef;
pub const IpcWaitKey = types.IpcWaitKey;
pub const IpcWaiter = types.IpcWaiter;
pub const ThreadWakeTarget = types.ThreadWakeTarget;
pub const IpcReceiverHint = types.IpcReceiverHint;
pub const IpcNotifyWaiter = types.IpcNotifyWaiter;
pub const IpcNotifyConsumeResult = ipc_state.IpcNotifyConsumeResult;
pub const IpcNotifyCompletion = ipc_state.IpcNotifyCompletion;
pub const FdWaitRegistrationKind = types.FdWaitRegistrationKind;
pub const FdWaitRegistrationRef = types.FdWaitRegistrationRef;
pub const FdWaitGroupRef = types.FdWaitGroupRef;
pub const FdWaitGroupState = types.FdWaitGroupState;
pub const FdWaitGroupSlot = types.FdWaitGroupSlot;
pub const FdWaitGroupSnapshot = types.FdWaitGroupSnapshot;
pub const FdWaitBinding = types.FdWaitBinding;
pub const TaskFdWaiter = types.TaskFdWaiter;
pub const PipeSlot = types.PipeSlot;
pub const IpcWaitList = types.IpcWaitList;
pub const IpcTransferredFd = types.IpcTransferredFd;
pub const IpcMessage = types.IpcMessage;
pub const IpcQueue = types.IpcQueue;
pub const IpcEndpointSlot = types.IpcEndpointSlot;
pub const IpcChannelSlot = types.IpcChannelSlot;
pub const IpcReplySlot = types.IpcReplySlot;
pub const IpcSendFd = types.IpcSendFd;
pub const IpcSendMessage = types.IpcSendMessage;
pub const IpcRecvFd = types.IpcRecvFd;
pub const IpcRecvResult = types.IpcRecvResult;
pub const IpcRecvOutcome = types.IpcRecvOutcome;
pub const native_page_size = types.native_page_size;
pub const dma_pool_max_pages = @import("kernel_abi_root").capsule_abi.dma_pool_max_pages;
pub const NativeVmoKind = types.NativeVmoKind;
pub const NativeVmoRef = types.NativeVmoRef;
pub const NativeCowTableRef = types.NativeCowTableRef;
pub const NativeVmoSlot = types.NativeVmoSlot;
pub const RamCacheSnapshot = @import("memory/ram_cache_policy.zig").Snapshot;
pub const NativeCowTableSlot = types.NativeCowTableSlot;
pub const VmaProt = types.VmaProt;
pub const MmapFlags = types.MmapFlags;
pub const VmaEntry = types.VmaEntry;
pub const VmaTable = types.VmaTable;
pub const NativeVmaFaultMapping = types.NativeVmaFaultMapping;
pub const NativeVmaDmaPinMode = types.NativeVmaDmaPinMode;
pub const NativeVmaPrepareKind = types.NativeVmaPrepareKind;
pub const NativeVmaFaultPlan = types.NativeVmaFaultPlan;
pub const max_vmo_logical_pages = types.max_vmo_logical_pages;
pub const checkedVmoPageCount = types.checkedVmoPageCount;
pub const RegionFreeRange = types.RegionFreeRange;
pub const FreePageList = types.FreePageList;
pub const PhysicalAccessTest = if (@import("builtin").is_test) @import("memory/physical_access_test.zig") else struct {};
pub const DmaRetentionTestHold = @import("memory/dma_retention.zig").TestHold;
pub const resetDmaRetentionForTest = @import("memory/dma_retention.zig").resetForTest;
pub const PageCapability = types.PageCapability;
pub const empty_process_descriptors_extra = types.empty_process_descriptors_extra;
pub const empty_vma_tables_extra = types.empty_vma_tables_extra;
pub const processPrincipalFromIndex = types.processPrincipalFromIndex;
pub const processIndexFromPrincipal = types.processIndexFromPrincipal;
pub const principalLabel = types.principalLabel;
pub const fdFlagsFromBits = types.fdFlagsFromBits;
pub const fdFlagsToBits = types.fdFlagsToBits;
pub const fdRightsFromBits = types.fdRightsFromBits;
pub const fdRightsToBits = types.fdRightsToBits;
pub const isFdRightsSubset = types.isFdRightsSubset;
pub const vmObjectBackingStoreStats = types.vmObjectBackingStoreStats;
pub const vmObjectBackingStoreBreakdown = types.vmObjectBackingStoreBreakdown;
pub const reclaimVmoBackingStorage = types.reclaimVmoBackingStorage;
pub const AnonymousMapCapacity = vma_state.AnonymousMapCapacity;
pub const VmoBackingStoreOwnerKind = types.VmoBackingStoreOwnerKind;
pub const vmoBackingStoreOwner = types.vmoBackingStoreOwner;
pub const VmoBackingStoreOwnershipFault = types.VmoBackingStoreOwnershipFault;
pub const vmoBackingStoreOwnershipFault = types.vmoBackingStoreOwnershipFault;
pub const allocEmptyVmoBackingPageStore = types.allocEmptyVmoBackingPageStore;
pub const vmoBackingPageStorePaddr = types.vmoBackingPageStorePaddr;
pub const setVmoBackingPageStorePaddr = types.setVmoBackingPageStorePaddr;
pub const setVmoBackingPageStorePaddrs = types.setVmoBackingPageStorePaddrs;
pub const freeVmoBackingPageStore = types.freeVmoBackingPageStore;
pub const BackedPage = types.BackedPage;
pub const snapshotVmoBackingPages = types.snapshotVmoBackingPages;
pub const resetVmoBackingPageStore = types.resetVmoBackingPageStore;
pub const kernelStaticStorageEndAddr = fd_state.kernelStaticStorageEndAddr;
pub const runtimeStorageBytes = types.runtimeStorageBytes;
pub const initRuntimeStorage = types.initRuntimeStorage;
pub const dmaAddressForResolvedPages = vma_state.dmaAddressForResolvedPages;
pub const InvocationStorageTestAllocator = if (@import("builtin").is_test) @import("memory/owned_storage.zig").TestAllocator else void;
pub const KernelState = struct {
    pub const low_memory_limit: u64 = @import("arch/x86_64/physical_layout.zig").low_memory_limit;

    process_descriptors: [process_count]ProcessDescriptor = [_]ProcessDescriptor{.{}} ** process_count,
    process_descriptors_extra: []ProcessDescriptor = empty_process_descriptors_extra[0..],
    process_capacity: usize = process_count,
    process_timers: @import("state/process_timer.zig").Store = .{},
    // KernelState exclusion protects publication and deferred PMM returns.
    // The state must not be copied/reset while this owner holds allocations.
    // Also owns never-published invocation workspace returns. Both lifetimes
    // are serialized by KernelState; rollback never touches published records.
    descriptor_storage: @import("memory/owned_storage.zig").Owner = .{},
    invocation_test_allocator: if (@import("builtin").is_test) ?@import("memory/owned_storage.zig").Allocator else void = if (@import("builtin").is_test) null else {},
    descriptor_lock: lock_diagnostics.Byte = .{},
    descriptor_test_probe: if (@import("builtin").is_test) ?*u8 else void = if (@import("builtin").is_test) null else {},
    active_process_count: usize = 0,
    fd_retired: @import("memory/owned_storage.zig").RetiredQueue = .{},
    fd_process_capacity: usize = types.process_count,
    event_fd_hints: [64]?fd_state.EventFdPair = @splat(null),
    fd_process_retired: bool = false,
    retired_fd_tables: ?*FdTable = null,
    retired_fd_objects: ?*KernelObjectSlot = null,
    retired_ipc_endpoints: ?*IpcEndpointSlot = null,
    retired_ipc_channels: ?*IpcChannelSlot = null,
    fd_tables: [process_count]FdTable = [_]FdTable{.{}} ** process_count,
    vma_tables: [process_count]VmaTable = [_]VmaTable{.{}} ** process_count,
    // KernelState excludes every FD directory reader. Bodies cannot move:
    // their entry-storage owners bind to their address and survive slot reuse.
    fd_tables_extra: slot_storage.SlotTable(FdTable) = .{},
    // Directory borrows end inside the accessor; VMA bodies stay at stable
    // addresses while fault handling uses them under AS/shared VM exclusion.
    vma_tables_extra: []*VmaTable = &.{},
    vma_directory_lock: lock_diagnostics.Byte = .{},
    vma_directory_test_probe: if (@import("builtin").is_test) ?*u8 else void = if (@import("builtin").is_test) null else {},
    vma_directory_storage: @import("memory/owned_storage.zig").Owner = .{},
    vma_body_storage: @import("memory/owned_storage.zig").Owner = .{},
    pool_allocator: ?@import("memory/owned_storage.zig").Allocator = null,
    discard_storage_cache: @import("memory/reclaim_cache.zig").Cache = .{},
    wait_storage_cache: @import("memory/reclaim_cache.zig").Cache = .{},
    object_directory_leaf: slot_storage.Leaf = .{},
    vmo_directory_leaf: slot_storage.Leaf = .{},
    fd_objects: slot_storage.SlotTable(KernelObjectSlot) = .{},
    // Candidate slots only: overlap checks still validate live payload/owner.
    pipes: slot_storage.SlotTable(PipeSlot) = .{},
    task_fd_waiters: slot_storage.SlotTable(TaskFdWaiter) = .{},
    // Enumerate timer records without scanning unrelated task FD waiters.
    // Pending completions and stale/disarmed objects stay indexed until
    // record retirement, so the index cannot hide a live registration.
    // Whether nextTimerWaiterDeadline may differ from the published clock
    // deadline. Every lock release used to rescan the timer waiters, but most
    // stateful syscalls (IPC doorbells, FS round trips) never touch them.
    // Set by every mutation of the scan's inputs, consumed under the lock.
    // Storage is zero-filled, so resets set it explicitly.
    timer_deadline_dirty: bool = true,
    fd_wait_groups: slot_storage.SlotTable(FdWaitGroupSlot) = .{},
    persistent_wait_sets: slot_storage.SlotTable(@import("state/persistent_wait_types.zig").Set) = .{},
    persistent_wait_threads: slot_storage.SlotTable(@import("state/persistent_wait_types.zig").ThreadEntry) = .{},
    // K owns the link table for each live group. After cancellation its
    // grants belong to the detached cache and are independently reclaimable.
    fd_wait_group_links: slot_storage.SlotTable(slot_storage.SlotTable(types.FdWaitLink)) = .{},
    // Conservative thread buckets: zero proves that cancellation has no
    // groups to scan. Collisions only retain the existing exact scan.
    // Includes both building and armed groups; protected with KernelState.
    fd_wait_group_thread_counts: slot_storage.SlotTable(u64) = .{},
    next_fd_wait_group_scan: usize = 0,
    irq_publish_slots: slot_storage.SlotTable(IrqPublishSlot) = .{},
    // Conservative IRQ candidates, not ownership/publication state. Once set,
    // a bit survives retirement/reuse until the non-concurrent table reset.
    next_fd_object_scan: usize = 0,
    next_pipe_scan: usize = 0,
    native_vmos: slot_storage.SlotTable(NativeVmoSlot) = .{},
    pager_lock: pager_state.Lock = .{},
    pager_ports: slot_storage.SlotTable(types.PagerPortSlot) = .{},
    pager_requests: slot_storage.SlotTable(types.PagerRequestSlot) = .{},
    pager_wait_histogram: [160]u64 = [_]u64{0} ** 160,
    pager_wait_samples: u64 = 0,
    pager_waiters: slot_storage.SlotTable(types.PagerWaiterSlot) = .{},
    pager_releases: slot_storage.SlotTable(types.PagerReleaseSlot) = .{},
    next_native_vmo_scan: usize = 0,
    pending_device_retirements: usize = 0,
    // Permanent reference to the read-only kernel clock page, created on first open.
    kernel_clock_page_vmo: NativeVmoRef = .{},
    pending_ram_cache_retirements: usize = 0,
    // VMO finalizers use KernelState; COW fault finalizers use shared-VM.
    // Only this hint is atomic across those domains. Draining actual slots
    // requires BOTH domains; an atomic hint never authorizes a slot access.
    pending_data_returns: usize = 0,
    native_cow_tables: slot_storage.SlotTable(NativeCowTableSlot) = .{},
    pending_cow_storage_return: u8 = 0,
    aslr_secret: u64 = 0x6a09_e667_f3bc_c909,
    aslr_sequence: u64 = 1,
    ipc_endpoints: slot_storage.SlotTable(IpcEndpointSlot) = .{},
    next_ipc_endpoint_scan: usize = 0,
    ipc_channels: slot_storage.SlotTable(IpcChannelSlot) = .{},
    next_ipc_channel_scan: usize = 0,
    ipc_replies: slot_storage.SlotTable(IpcReplySlot) = .{},
    ipc_cancel_writable_pending: bool = false,
    next_ipc_reply_scan: usize = 0,
    zero_physical_page_hook: ?*const fn (paddr: u64) bool = null,
    debug_process_lifecycle_hook: ?*const fn (state: *const KernelState, principal: PrincipalId, reason: DebugProcessLifecycleReason) void = null,

    object_reference_slots: slot_storage.SlotTable(types.ObjectReferences) = .{},
    clock_reference: @import("memory/reference_index.zig").Node = .{},
    reference_nodes: @import("memory/reference_index.zig").Pool = .{},

    /// K excludes FD/IPC publishers and record borrowers. Retry through the
    /// original issuer even when no later tracked object is created.
    pub fn retryReferenceStorage(self: *KernelState) void {
        if (self.reference_nodes.needs_reclaim) self.reference_nodes.reclaim();
        if (ReferenceIndex.pendingStorage(&self.object_reference_slots)) self.object_reference_slots.reclaim();
    }

    pub fn poolAllocator(self: *KernelState) KernelError!@import("memory/owned_storage.zig").Allocator {
        if (self.pool_allocator) |allocator| return allocator;
        if (@import("builtin").is_test) return slot_storage.hostTestAllocator();
        return KernelError.OutOfFreePages;
    }
    pub fn waitPoolAllocator(self: *KernelState) KernelError!@import("memory/owned_storage.zig").Allocator {
        return self.wait_storage_cache.allocator(try self.poolAllocator());
    }
    pub fn allocateWaitPool(self: *KernelState, table: anytype) KernelError!@TypeOf(table.*).Allocation {
        return table.allocate(try self.waitPoolAllocator(), null, std.math.maxInt(u32)) catch return KernelError.OutOfFreePages;
    }
    pub fn allocatePool(self: *KernelState, table: anytype, leaf: ?*slot_storage.Leaf, max_index: u32) KernelError!@TypeOf(table.*).Allocation {
        if (comptime @TypeOf(table.*) == slot_storage.SlotTable(KernelObjectSlot) or
            @TypeOf(table.*) == slot_storage.SlotTable(IpcEndpointSlot) or
            @TypeOf(table.*) == slot_storage.SlotTable(IpcChannelSlot)) table.return_queue = &self.fd_retired;
        // Allocation can roll back unused draft metadata even on success.
        // Transfer rejected returns after draft.finish, while K still excludes
        // borrowers; unrelated syscalls no longer scan these owners for us.
        defer if (comptime @TypeOf(table.*) == slot_storage.SlotTable(KernelObjectSlot) or
            @TypeOf(table.*) == slot_storage.SlotTable(IpcEndpointSlot) or
            @TypeOf(table.*) == slot_storage.SlotTable(IpcChannelSlot)) table.reclaim();
        return table.allocate(try self.poolAllocator(), leaf, max_index) catch return KernelError.OutOfFreePages;
    }
    /// Test/shutdown storage teardown; caller already excluded IRQ/AS readers
    /// and finalized payload resources. FD K borrows must have ended; stable
    /// FD table bodies and nested owners must outlive entry/pool teardown.
    pub fn deinitPools(self: *KernelState) void {
        @import("state/vm_reset.zig").assertQueuesEmpty();
        var identities = self.native_vmos.iterator();
        while (identities.next()) |item| {
            if (item.value.kind == .identity or !item.value.logical_anchor.isNull() or item.value.anchor_edge.target != null)
                @panic("deinitPools requires finalized identity resources");
        }
        persistent_wait.clearAll(self);
        self.persistent_wait_sets.deinit();
        self.persistent_wait_threads.deinit();
        @import("state/fd_capability.zig").deinit(self);
        self.fd_tables_extra.deinit();
        // Source borrowers ended with the existing pool-teardown contract.
        // Retired node grants retain their issuer even after source teardown.
        self.process_timers.records.deinit();
        self.process_timers.index = .{};
        self.reference_nodes.nodes.deinit();
        self.object_reference_slots.deinit();
        inline for (.{ "pipes", "ipc_channels" }) |name| {
            var iterator = @field(self, name).iterator();
            while (iterator.next()) |item| for (&item.value.waiters) |*list| list.waiters.deinitInto(&@field(self, name).body_owner);
        }
        inline for (.{ "ipc_endpoints", "ipc_replies" }) |name| {
            var iterator = @field(self, name).iterator();
            while (iterator.next()) |item| item.value.waiters.waiters.deinitInto(&@field(self, name).body_owner);
        }
        var groups = self.fd_wait_group_links.iterator();
        while (groups.next()) |item| item.value.deinitInto(&self.fd_wait_group_links.body_owner);
        inline for (.{ "fd_objects", "pipes", "native_vmos", "native_cow_tables", "ipc_endpoints", "ipc_channels", "ipc_replies", "task_fd_waiters", "fd_wait_groups", "fd_wait_group_links", "fd_wait_group_thread_counts", "irq_publish_slots", "pager_ports", "pager_requests", "pager_waiters", "pager_releases" }) |name| @field(self, name).deinit();
        _ = self.fd_retired.reclaim();
        std.debug.assert(self.fd_retired.head == null);
        _ = self.wait_storage_cache.reclaim();
        _ = self.discard_storage_cache.reclaim();
    }
    pub const IpcChannelPair = struct {
        a: Fd,
        b: Fd,
    };

    pub const beginInvocationStorage = memory_state.beginInvocationStorage;
    pub const retryInvocationStorage = memory_state.retryInvocationStorage;
    pub const pageAlignUp = memory_state.pageAlignUp;
    pub const pageAlignDown = memory_state.pageAlignDown;
    pub const isPageAligned = memory_state.isPageAligned;
    pub const mixAslr64 = memory_state.mixAslr64;
    pub const nextAslrWord = memory_state.nextAslrWord;
    pub const fillRandomBytes = memory_state.fillRandomBytes;
    pub const checkedEnd = vma_state.checkedEnd;
    pub const nativeVmoSlot = vmo_state.nativeVmoSlot;
    pub const nativeVmoSlotConst = vmo_state.nativeVmoSlotConst;
    pub const clearNativeVmoSlot = vmo_state.clearNativeVmoSlot;
    pub const hasPendingDataReturns = vmo_state.hasPendingDataReturns;
    pub const drainPendingDataReturns = vmo_state.drainPendingDataReturns;
    pub const releaseNativeVmoOwnedPages = vmo_state.releaseNativeVmoOwnedPages;
    pub const createNativeVmoWithPageStore = vmo_state.createNativeVmoWithPageStore;
    pub const createNativeVmo = vmo_state.createNativeVmo;
    pub const publishNativeVmoParent = vmo_state.publishNativeVmoParent;
    pub const createNativePageView = vmo_state.createNativePageView;
    pub const createNativeIdentity = vmo_state.createNativeIdentity;
    pub const createIdentityVmoFd = vmo_state.createIdentityVmoFd;
    pub const logicalBindingForFd = vmo_state.logicalBindingForFd;
    pub const createNativeBoundPageView = vmo_state.createNativeBoundPageView;
    pub const pageViewProtAllowed = vma_state.pageViewProtAllowed;
    pub const nativeVmaFaultBackingUnavailable = vma_state.nativeVmaFaultBackingUnavailable;
    pub const nativeVmoSparsePageViewHole = vmo_state.nativeVmoSparsePageViewHole;
    pub const nativeVmoUnsuppliedPagerPage = vmo_state.nativeVmoUnsuppliedPagerPage;
    pub const nativeVmoAnonymousLeafResidentPages = vmo_state.nativeVmoAnonymousLeafResidentPages;
    pub const refreshNativePageView = vmo_state.refreshNativePageView;
    pub const nativePageViewRefreshAuthority = vmo_state.nativePageViewRefreshAuthority;
    pub const createNativeDeviceMemoryBacking = vmo_state.createNativeDeviceMemoryBacking;
    pub const kernelClockPageVmo = vmo_state.kernelClockPageVmo;
    pub const activateNativeDeviceMemory = vmo_state.activateNativeDeviceMemory;
    pub const nextDeviceMemoryRetirement = vmo_state.nextDeviceMemoryRetirement;
    pub const finishDeviceMemoryRetirement = vmo_state.finishDeviceMemoryRetirement;
    pub const syncNativeRamCacheState = vmo_state.syncNativeRamCacheState;
    pub const nextRamCacheRetirement = vmo_state.nextRamCacheRetirement;
    pub const finishRamCacheRetirement = vmo_state.finishRamCacheRetirement;
    pub const deviceMemoryPhysicalBounds = vmo_state.deviceMemoryPhysicalBounds;
    pub const deviceMemoryCacheConflict = vmo_state.deviceMemoryCacheConflict;
    pub const nativeVmoDevicePatSlot = vmo_state.nativeVmoDevicePatSlot;
    pub const ensureNativeVmoPageStore = vmo_state.ensureNativeVmoPageStore;
    pub const retainNativeVmo = vmo_state.retainNativeVmo;
    pub const releaseNativeVmo = vmo_state.releaseNativeVmo;
    pub const releaseNativeVmoWithFreeList = vmo_state.releaseNativeVmoWithFreeList;
    pub const releaseIpcMessage = ipc_state.releaseIpcMessage;
    pub const releaseIpcMessageWithFreeList = ipc_state.releaseIpcMessageWithFreeList;
    pub const clearIpcQueue = ipc_state.clearIpcQueue;
    pub const clearIpcQueueWithFreeList = ipc_state.clearIpcQueueWithFreeList;
    pub const ipcEndpointSlot = ipc_state.ipcEndpointSlot;
    pub const ipcEndpointSlotConst = ipc_state.ipcEndpointSlotConst;
    pub const clearIpcEndpointSlot = ipc_state.clearIpcEndpointSlot;
    pub const clearIpcEndpointSlotWithFreeList = ipc_state.clearIpcEndpointSlotWithFreeList;
    pub const createIpcEndpoint = ipc_state.createIpcEndpoint;
    pub const ipcChannelSlot = ipc_state.ipcChannelSlot;
    pub const ipcChannelSlotConst = ipc_state.ipcChannelSlotConst;
    pub const createIpcChannel = ipc_state.createIpcChannel;
    pub const releaseIpcChannelHandle = ipc_state.releaseIpcChannelHandle;
    pub const releaseIpcChannelHandleWithFreeList = ipc_state.releaseIpcChannelHandleWithFreeList;
    pub const ipcReplySlot = ipc_state.ipcReplySlot;
    pub const ipcReplySlotConst = ipc_state.ipcReplySlotConst;
    pub const clearIpcReplySlot = ipc_state.clearIpcReplySlot;
    pub const clearIpcReplySlotWithFreeList = ipc_state.clearIpcReplySlotWithFreeList;
    pub const createIpcReply = ipc_state.createIpcReply;
    pub const pipeSlot = pipe_state.pipeSlot;
    pub const pipeSlotConst = pipe_state.pipeSlotConst;
    pub const createPipe = pipe_state.createPipe;
    pub const clearPipeSlot = pipe_state.clearPipeSlot;
    pub const releasePipeEndpoint = pipe_state.releasePipeEndpoint;
    pub const pipeEndpointFromPayload = pipe_state.pipeEndpointFromPayload;
    pub const pipeEndpointForFd = pipe_state.pipeEndpointForFd;
    pub const pipeUsed = pipe_state.pipeUsed;
    pub const pipeFree = pipe_state.pipeFree;
    pub const pipeWritableReady = pipe_state.pipeWritableReady;
    pub const pipeWritableReadyForBytes = pipe_state.pipeWritableReadyForBytes;
    pub const pipeReadyEventsForEndpoint = pipe_state.pipeReadyEventsForEndpoint;
    pub const pipeReadyEventsForFd = pipe_state.pipeReadyEventsForFd;
    pub const pipeReadyEventsForSide = pipe_state.pipeReadyEventsForSide;
    pub const pipeReadBytes = pipe_state.pipeReadBytes;
    pub const pipeWriteBytes = pipe_state.pipeWriteBytes;
    pub const resetNativeIpcObjects = ipc_state.resetNativeIpcObjects;
    pub const nativeVmoRefCount = vmo_state.nativeVmoRefCount;
    pub const nativeVmoSize = vmo_state.nativeVmoSize;
    pub const growUniqueAnonymousVmo = vmo_state.growUniqueAnonymousVmo;
    pub const growVmoFdWithPages = vmo_state.growVmoFdWithPages;
    pub const nativeVmoHasPageStore = vmo_state.nativeVmoHasPageStore;
    pub const nativeVmoPagePaddr = vmo_state.nativeVmoPagePaddr;
    pub const nativeVmoPagePaddrOrHole = vmo_state.nativeVmoPagePaddrOrHole;
    pub const nativeVmoOwnPagePaddr = vmo_state.nativeVmoOwnPagePaddr;
    pub const nativeVmoResolvedPagePaddr = vmo_state.nativeVmoResolvedPagePaddr;
    pub const nativeVmoResolvedPagePaddrOrZero = vmo_state.nativeVmoResolvedPagePaddrOrZero;
    pub const nativeVmoIsSparsePageView = vmo_state.nativeVmoIsSparsePageView;
    pub const resolveOrInstallNativeVmoPage = vmo_state.resolveOrInstallNativeVmoPage;
    pub const nativeVmoIsZeroOnDemand = vmo_state.nativeVmoIsZeroOnDemand;
    pub const nativeRamCachePages = vmo_state.nativeRamCachePages;
    pub const prepareNativeRamCacheLifetime = vmo_state.prepareNativeRamCacheLifetime;
    pub const retiredRamCacheOwner = vmo_state.retiredRamCacheOwner;
    pub const validateRetiredRamCachePages = vmo_state.validateRetiredRamCachePages;
    pub const validateRamCacheMappings = vmo_state.validateRamCacheMappings;
    pub const nativeVmoHasParent = vmo_state.nativeVmoHasParent;
    pub const nativeVmoIsShadow = vmo_state.nativeVmoIsShadow;
    pub const nativeVmoRefsEqual = vmo_state.nativeVmoRefsEqual;
    pub const nativeCowTableSlot = vmo_state.nativeCowTableSlot;
    pub const nativeCowTableSlotConst = vmo_state.nativeCowTableSlotConst;
    pub const createNativeCowTable = vmo_state.createNativeCowTable;
    pub const retainNativeCowTable = vmo_state.retainNativeCowTable;
    pub const clearNativeCowPageSlots = vmo_state.clearNativeCowPageSlots;
    pub const releaseNativeCowTable = vmo_state.releaseNativeCowTable;
    pub const nativeCowPagePaddr = vmo_state.nativeCowPagePaddr;
    pub const nativeCowTableIsUnique = vmo_state.nativeCowTableIsUnique;
    pub const dirtyCowMappingProt = vmo_state.dirtyCowMappingProt;
    pub const setNativeCowPagePaddr = vmo_state.setNativeCowPagePaddr;
    pub const entryCowPageIndex = vmo_state.entryCowPageIndex;
    pub const installPrivateZeroPage = @import("state/vmo.zig").installPrivateZeroPage;
    pub const resolvePrivateZeroFaultLocked = @import("state/vmo.zig").resolvePrivateZeroFaultLocked;
    pub const resolveNativeVmaContent = vma_state.resolveNativeVmaContent;
    pub const entryDirtyPagePaddr = vmo_state.entryDirtyPagePaddr;
    pub const ensureEntryCowTable = vmo_state.ensureEntryCowTable;
    pub const detachSharedEntryCowTable = vmo_state.detachSharedEntryCowTable;
    pub const releaseUnmappedAnonymousVmoPageRange = vmo_state.releaseUnmappedAnonymousVmoPageRange;
    pub const readFdVmoBytes = vmo_state.readFdVmoBytes;
    pub const installNativeVmoPages = vmo_state.installNativeVmoPages;
    pub const installNativeVmoPageViewPages = vmo_state.installNativeVmoPageViewPages;
    pub const fdIndex = fd_state.fdIndex;
    pub const finishFdGrowth = @import("state/fd_capability.zig").finishGrowth;
    pub const retireFdStorage = @import("state/fd_capability.zig").retireTable;
    pub const reclaimFdCapabilities = @import("state/fd_capability.zig").reclaim;
    pub const ensureFdTableCapacity = process_state.ensureFdTableCapacity;
    pub const releaseFdStorage = process_state.releaseFdStorage;
    pub const reclaimFdStorage = process_state.reclaimFdStorage;
    pub const findFreeFd = fd_state.findFreeFd;
    pub const nextObjectGeneration = fd_state.nextObjectGeneration;
    pub const objectOwner = fd_state.objectOwner;
    pub const irqPublishSlotForRef = fd_state.irqPublishSlotForRef;
    pub const irqPublishSlotForRefConst = fd_state.irqPublishSlotForRefConst;
    pub const publishIrqObject = fd_state.publishIrqObject;
    pub const unpublishIrqObject = fd_state.unpublishIrqObject;
    pub const irqPublishedEventCount = fd_state.irqPublishedEventCount;
    pub const irqPublishedEventPending = fd_state.irqPublishedEventPending;
    pub const acknowledgeIrqEventCountForFd = fd_state.acknowledgeIrqEventCountForFd;
    pub const releaseMmioRegionObject = fd_state.releaseMmioRegionObject;
    pub const mmioPhysicalCacheConflict = fd_state.mmioPhysicalCacheConflict;
    pub const releaseDmaBufferObject = fd_state.releaseDmaBufferObject;
    pub const releaseDmaMappingObject = fd_state.releaseDmaMappingObject;
    pub const kernelObjectIsPinnedUserObject = fd_state.kernelObjectIsPinnedUserObject;
    pub const revokeOwnedPinnedUserObjectsWithFreeList = fd_state.revokeOwnedPinnedUserObjectsWithFreeList;
    pub const releaseIrqObject = fd_state.releaseIrqObject;
    pub const objectPayloadMatches = fd_state.objectPayloadMatches;
    pub const releaseKernelObjectPayload = fd_state.releaseKernelObjectPayload;
    pub const releaseKernelObjectPayloadWithFreeList = fd_state.releaseKernelObjectPayloadWithFreeList;
    pub const clearKernelObjectSlot = fd_state.clearKernelObjectSlot;
    pub const clearKernelObjectSlotWithFreeList = fd_state.clearKernelObjectSlotWithFreeList;
    pub const resetKernelObjectTable = fd_state.resetKernelObjectTable;
    pub const resetNativeVmoTable = fd_state.resetNativeVmoTable;
    pub const createKernelObject = fd_state.createKernelObject;
    pub const kernelObjectSlot = fd_state.kernelObjectSlot;
    pub const kernelObjectSlotConst = fd_state.kernelObjectSlotConst;
    pub const retainKernelObject = fd_state.retainKernelObject;
    pub const releaseKernelObject = fd_state.releaseKernelObject;
    pub const releaseKernelObjectWithFreeList = fd_state.releaseKernelObjectWithFreeList;
    pub const kernelObjectRefCount = fd_state.kernelObjectRefCount;
    pub const allocKernelSlice = process_state.allocKernelSlice;
    pub const processPrincipal = process_state.processPrincipal;
    pub const isActiveProcess = process_state.isActiveProcess;
    pub const processDescriptor = process_state.processDescriptor;
    pub const processStatus = process_state.processStatus;
    pub const isBootstrapOwner = process_state.isBootstrapOwner;
    pub const hasActivePrincipal = process_state.hasActivePrincipal;
    pub const requireActiveProcess = process_state.requireActiveProcess;
    pub const requireActivePrincipal = process_state.requireActivePrincipal;
    pub const extraIndex = process_state.extraIndex;
    pub const processDescriptorSlotConst = process_state.processDescriptorSlotConst;
    pub const tryProcessLabel = process_state.tryProcessLabel;
    pub const processCapacitySnapshot = process_state.processCapacitySnapshot;
    pub const fdTableForProcessIndex = process_state.fdTableForProcessIndex;
    pub const fdTableForProcessIndexConst = process_state.fdTableForProcessIndexConst;
    pub const vmaTableForProcessIndex = process_state.vmaTableForProcessIndex;
    pub const vmaTableForProcessIndexConst = process_state.vmaTableForProcessIndexConst;
    pub const getFdTable = process_state.getFdTable;
    pub const getFdTableConst = process_state.getFdTableConst;
    pub const grantFdsForProcessCreate = process_state.grantFdsForProcessCreate;
    pub const cloneFdTableForFork = process_state.cloneFdTableForFork;
    pub const cloneVmaTableForFork = vma_state.cloneVmaTableForFork;
    pub const forkCowEligible = vma_state.forkCowEligible;
    pub const ownerHasPinnedUserObject = vma_state.ownerHasPinnedUserObject;
    pub const markForkCowVmasCommitted = vma_state.markForkCowVmasCommitted;
    pub const detachForkChildDirtyCowTables = vma_state.detachForkChildDirtyCowTables;
    pub const copyForkAnonymousPresentPageToChild = vma_state.copyForkAnonymousPresentPageToChild;
    pub const getVmaTable = vma_state.getVmaTable;
    pub const getVmaTableConst = vma_state.getVmaTableConst;
    pub const fdTableForActiveProcess = fd_state.fdTableForActiveProcess;
    pub const fdTableForActiveProcessConst = fd_state.fdTableForActiveProcessConst;
    pub const fdEntryConst = fd_state.fdEntryConst;
    pub const vmaEntryConst = vma_state.vmaEntryConst;
    pub const vmaEntryForVaConst = vma_state.vmaEntryForVaConst;
    pub const userRangeIsUnbackedMmioReservation = vma_state.userRangeIsUnbackedMmioReservation;
    pub const vmaProtAllowsFault = vma_state.vmaProtAllowsFault;
    pub const nativeFaultMappingProt = vma_state.nativeFaultMappingProt;
    pub const nativeVmaFaultMappingForEntry = vma_state.nativeVmaFaultMappingForEntry;
    pub const nativeVmaFaultMapping = vma_state.nativeVmaFaultMapping;
    pub const nativeVmaDmaPinMode = vma_state.nativeVmaDmaPinMode;
    pub const nativeVmaInitialMapping = vma_state.nativeVmaInitialMapping;
    pub const prepareNativeVmaFaultMapping = vma_state.prepareNativeVmaFaultMapping;
    pub const commitFreshNativeVmaFaultMapping = vma_state.commitFreshNativeVmaFaultMapping;
    pub const commitNativeVmaFaultMappingResult = vma_state.commitNativeVmaFaultMappingResult;
    pub const commitNativeVmaFaultMapping = vma_state.commitNativeVmaFaultMapping;
    pub const copyPhysicalPage = vma_state.copyPhysicalPage;
    pub const replaceVmaPageWithAnonymousPrivatePage = vma_state.replaceVmaPageWithAnonymousPrivatePage;
    pub const prepareNativeVmaCowMapping = vma_state.prepareNativeVmaCowMapping;
    pub const commitNativeVmaCowMapping = vma_state.commitNativeVmaCowMapping;
    pub const nativeVmaCowPlanSourceIsCurrent = vma_state.nativeVmaCowPlanSourceIsCurrent;
    pub const ensureNativeVmaCowMappingLockedSlow = vma_state.ensureNativeVmaCowMappingLockedSlow;
    pub const setVmaProtRange = vma_state.setVmaProtRange;
    pub const nativeVmoRefForFd = vmo_state.nativeVmoRefForFd;
    pub const nativeVmoRefForKernelObject = vmo_state.nativeVmoRefForKernelObject;
    pub const kernelObjectMatchesNativeVmo = vmo_state.kernelObjectMatchesNativeVmo;
    pub const nativeVmoRefForRevokeFd = vmo_state.nativeVmoRefForRevokeFd;
    pub const nativeVmoMappingsOverlapPinnedUserObjects = vmo_state.nativeVmoMappingsOverlapPinnedUserObjects;
    pub const nativeVmoTreeMappingsOverlapPinnedUserObjects = vmo_state.nativeVmoTreeMappingsOverlapPinnedUserObjects;
    pub const revokeNativeVmoFromFdTablesWithFreeList = vmo_state.revokeNativeVmoFromFdTablesWithFreeList;
    pub const revokeNativeVmoFromIpcMessagesWithFreeList = vmo_state.revokeNativeVmoFromIpcMessagesWithFreeList;
    pub const revokeNativeVmoFromVmaTablesWithFreeList = vmo_state.revokeNativeVmoFromVmaTablesWithFreeList;
    pub const revokeVmoFdWithFreeList = vmo_state.revokeVmoFdWithFreeList;
    pub const releaseFdTableForProcessIndex = vma_state.releaseFdTableForProcessIndex;
    pub const releaseFdTableForProcessIndexWithFreeList = vma_state.releaseFdTableForProcessIndexWithFreeList;
    pub const releaseVmaCowPageRange = vma_state.releaseVmaCowPageRange;
    pub const releaseVmaCowResources = vma_state.releaseVmaCowResources;
    pub const releaseVmaTableForProcessIndex = vma_state.releaseVmaTableForProcessIndex;
    pub const releaseVmaTableForProcessIndexWithFreeList = vma_state.releaseVmaTableForProcessIndexWithFreeList;
    pub const releasePrincipalNativeMemory = vma_state.releasePrincipalNativeMemory;
    pub const replaceVmaTableForExec = vma_state.replaceVmaTableForExec;
    pub const resetProcessRuntimeTables = vma_state.resetProcessRuntimeTables;
    pub const findFreeVma = vma_state.findFreeVma;
    pub const selectPreparedVmaIndexForTest = vma_state.selectPreparedVmaIndexForTest;
    pub const refreshVmaReferences = vma_state.refreshVmaReferences;
    pub const installVmaEntry = vma_state.installVmaEntry;
    pub const clearVmaEntry = vma_state.clearVmaEntry;
    pub const removeActiveVmaIndex = vma_state.removeActiveVmaIndex;
    pub const vmaRangeOverlaps = vma_state.vmaRangeOverlaps;
    pub const findFreeUserMapVa = vma_state.findFreeUserMapVa;
    pub const userMapRangeIsFree = vma_state.userMapRangeIsFree;
    pub const rangeOverlapsPinnedUserObject = vma_state.rangeOverlapsPinnedUserObject;
    pub const rangeOverlapsPinnedUserObjectExcept = vma_state.rangeOverlapsPinnedUserObjectExcept;
    pub const rangeConflictsWithDmaDerivation = vma_state.rangeConflictsWithDmaDerivation;
    pub const vmaProtAllowedByRights = vma_state.vmaProtAllowedByRights;
    pub const vmaMaxProtForRights = vma_state.vmaMaxProtForRights;
    pub const vmaProtAllowedByMax = vma_state.vmaProtAllowedByMax;
    pub const createAnonymousVmoFd = vma_state.createAnonymousVmoFd;
    pub const createPagerVmoFd = vma_state.createPagerVmoFd;
    pub const createPagerPortFd = pager_state.createPortFd;
    pub const attachPagerVmo = pager_state.attach;
    pub const pagerPortRefForFd = pager_state.portRefForFd;
    pub const pagerProcessControlsPort = pager_state.processControlsPort;
    pub const requestPagerFault = pager_state.requestFault;
    pub const peekPagerEvent = pager_state.peekEvent;
    pub const consumePagerEvent = pager_state.consumeEvent;
    pub const pagerVmoForKey = pager_state.vmoForKey;
    pub const pagerRequestCovers = pager_state.requestCovers;
    pub const pagerPageFailed = pager_state.pageFailed;
    pub const pendingPagerFaultPage = vma_state.pendingPagerFaultPage;
    pub const registerPagerPortWait = pager_state.registerPortWait;
    pub const cancelPagerPortWait = pager_state.cancelPortWait;
    pub const completePagerRequest = pager_state.completeRequest;
    pub const completePagerPublishedRange = pager_state.completePublishedRange;
    pub const pagerVmoReleased = pager_state.vmoReleased;
    pub const pagerPortClosed = pager_state.portClosed;
    pub const pagerOwnerDied = pager_state.ownerDied;
    pub const publishPagerPages = vmo_state.publishPagerPages;
    pub const createAnonymousVmoFdWithPages = vma_state.createAnonymousVmoFdWithPages;
    pub const openKernelClockPageFd = vma_state.openKernelClockPageFd;
    pub const dropThreadIdentityVmasForExec = vma_state.dropThreadIdentityVmasForExec;
    pub const createZeroOnDemandVmoFd = vma_state.createZeroOnDemandVmoFd;
    pub const createContiguousVmoFdWithPages = vma_state.createContiguousVmoFdWithPages;
    pub const createAnonymousVmaWithPages = vma_state.createAnonymousVmaWithPages;
    pub const anonymousMapCapacity = vma_state.anonymousMapCapacity;
    pub const createVmaWithRetainedVmo = vma_state.createVmaWithRetainedVmo;
    pub const fdInfo = fd_state.fdInfo;
    pub const fdVmoLifetimeInfo = fd_state.fdVmoLifetimeInfo;
    pub const eventReadCounter = fd_state.eventReadCounter;
    pub const eventWriteCounter = fd_state.eventWriteCounter;
    pub const eventWakeOwnersForFd = fd_state.eventWakeOwnersForFd;
    pub const timerDueCount = fd_state.timerDueCount;
    pub const timerNextWakeNs = fd_state.timerNextWakeNs;
    pub const timerReadExpirations = fd_state.timerReadExpirations;
    pub const timerFdState = fd_state.timerFdState;
    pub const setTimerFd = fd_state.setTimerFd;
    pub const fdIpcReadable = fd_state.fdIpcReadable;
    pub const fdIpcWritable = fd_state.fdIpcWritable;
    pub const fdPollEvents = fd_state.fdPollEvents;
    pub const fdPollEventsWithWriteMin = fd_state.fdPollEventsWithWriteMin;
    pub const fdNextWakeNs = fd_state.fdNextWakeNs;
    pub const fdPayloadWithRightsConst = fd_state.fdPayloadWithRightsConst;
    pub const fdPayloadWithRights = fd_state.fdPayloadWithRights;
    pub const processFromPayload = process_state.processFromPayload;
    pub const threadFromPayload = process_state.threadFromPayload;
    pub const processObjectForFd = process_state.processObjectForFd;
    pub const processObjectTargetsCurrentGeneration = process_state.processObjectTargetsCurrentGeneration;
    pub const threadObjectForFd = process_state.threadObjectForFd;
    pub const createProcessFd = process_state.createProcessFd;
    pub const createThreadFd = process_state.createThreadFd;
    pub const setProcessObjectStateForFd = process_state.setProcessObjectStateForFd;
    pub const setThreadObjectStateForFd = process_state.setThreadObjectStateForFd;
    pub const markProcessObjectsExited = process_state.markProcessObjectsExited;
    pub const markThreadObjectsExitedForPrincipal = process_state.markThreadObjectsExitedForPrincipal;
    pub const markThreadObjectsExitedBySlot = process_state.markThreadObjectsExitedBySlot;
    pub const deviceObjectForFd = fd_state.deviceObjectForFd;
    pub const dmaBufferObjectForFd = fd_state.dmaBufferObjectForFd;
    pub const irqObjectForFd = fd_state.irqObjectForFd;
    pub const irqKindMatchesInterrupt = fd_state.irqKindMatchesInterrupt;
    pub const appendUniquePrincipal = fd_state.appendUniquePrincipal;
    pub const recordDeviceInterruptEvent = fd_state.recordDeviceInterruptEvent;
    pub const recordInterruptEvent = fd_state.recordInterruptEvent;
    pub const irqEventCountForFd = fd_state.irqEventCountForFd;
    pub const createDeviceFd = fd_state.createDeviceFd;
    pub const createPlatformDeviceFd = fd_state.createPlatformDeviceFd;
    pub const publishMmioOverlayAddress = fd_state.publishMmioOverlayAddress;
    pub const createMmioRegionFd = fd_state.createMmioRegionFd;
    pub const createDmaBufferFd = fd_state.createDmaBufferFd;
    pub const createDmaMappingFd = fd_state.createDmaMappingFd;
    pub const createDmaMappingFdWithBacking = fd_state.createDmaMappingFdWithBacking;
    pub const createIrqFd = fd_state.createIrqFd;
    pub const createTimerFd = fd_state.createTimerFd;
    pub const createEventFd = fd_state.createEventFd;
    pub const pipeRights = pipe_state.pipeRights;
    pub const createPipePairFds = pipe_state.createPipePairFds;
    pub const createSerialFdAt = fd_state.createSerialFdAt;
    pub const mmapFd = vma_state.mmapFd;
    pub const mmapFdIntoProcess = vma_state.mmapFdIntoProcess;
    pub const munmapRangeWithFreeList = vma_state.munmapRangeWithFreeList;
    pub const prepareMunmapRangeWithFreeList = vma_state.prepareMunmapRangeWithFreeList;
    pub const discardMunmapPrepared = vma_state.discardMunmapPrepared;
    pub const commitMunmapPrepared = vma_state.commitMunmapPrepared;
    pub const prepareFixedAnonymousMmap = vma_state.prepareFixedAnonymousMmap;
    pub const prepareFixedFdMmap = vma_state.prepareFixedFdMmap;
    pub const prepareFixedFdMmapIntoProcess = vma_state.prepareFixedFdMmapIntoProcess;
    pub const discardFixedMmapPrepared = vma_state.discardFixedMmapPrepared;
    pub const commitFixedMmapPrepared = vma_state.commitFixedMmapPrepared;
    pub const mremapRangeWithFreeList = vma_state.mremapRangeWithFreeList;
    pub const vmaRemapSourceAllowed = vma_state.vmaRemapSourceAllowed;
    pub const prepareMremapWithFreeList = vma_state.prepareMremapWithFreeList;
    pub const discardMremapPrepared = vma_state.discardMremapPrepared;
    pub const commitMremapPrepared = vma_state.commitMremapPrepared;
    pub const prepareFdReference = fd_state.prepareFdReference;
    pub const publishFdReference = fd_state.publishFdReference;
    pub const unpublishFdReference = fd_state.unpublishFdReference;
    pub const installFdPrepared = fd_state.installFdPrepared;
    pub const installFd = fd_state.installFd;
    pub const closeFd = fd_state.closeFd;
    pub const closeFdWithFreeList = fd_state.closeFdWithFreeList;
    pub const closeCloexecFdsWithFreeList = fd_state.closeCloexecFdsWithFreeList;
    pub const dupFd = fd_state.dupFd;
    pub const replaceFd = fd_state.replaceFd;
    pub const setFdFlags = fd_state.setFdFlags;
    pub const transferFd = fd_state.transferFd;
    pub const endpointRights = ipc_state.endpointRights;
    pub const replySendRights = ipc_state.replySendRights;
    pub const createIpcEndpointFd = ipc_state.createIpcEndpointFd;
    pub const createIpcChannelPairFds = ipc_state.createIpcChannelPairFds;
    pub const ipcMessageQueueForSend = ipc_state.ipcMessageQueueForSend;
    pub const endpointRefEqual = ipc_state.endpointRefEqual;
    pub const channelRefEqual = ipc_state.channelRefEqual;
    pub const replyRefEqual = ipc_state.replyRefEqual;
    pub const ipcPayloadReceivesFromSendPayload = ipc_state.ipcPayloadReceivesFromSendPayload;
    pub const ipcRecvWaitKeyFromPayload = ipc_state.ipcRecvWaitKeyFromPayload;
    pub const ipcRecvWaitKeyFromSendPayload = ipc_state.ipcRecvWaitKeyFromSendPayload;
    pub const ipcWaitListForRecvPayload = ipc_state.ipcWaitListForRecvPayload;
    pub const ipcWaitListForSendPayload = ipc_state.ipcWaitListForSendPayload;
    pub const registerIpcPollWaitersForFd = ipc_state.registerIpcPollWaitersForFd;
    pub const registerIpcRecvCompletionWaiterForFd = ipc_state.registerIpcRecvCompletionWaiterForFd;
    pub const unregisterIpcPollWaitersForFd = ipc_state.unregisterIpcPollWaitersForFd;
    pub const ipcRecvFdMatchesRegistration = ipc_state.ipcRecvFdMatchesRegistration;
    pub const pipeWaitListForEndpoint = pipe_state.pipeWaitListForEndpoint;
    pub const registerPipeWaiterForFd = pipe_state.registerPipeWaiterForFd;
    pub const unregisterPipeWaiterForFd = pipe_state.unregisterPipeWaiterForFd;
    pub const takePipeWaiters = pipe_state.takePipeWaiters;
    pub const registerTaskReadableWaiterForFd = fd_state.registerTaskReadableWaiterForFd;
    pub const unregisterTaskReadableWaiterForThread = fd_state.unregisterTaskReadableWaiterForThread;
    pub const unregisterFdWaitersForThread = fd_state.unregisterFdWaitersForThread;
    pub const beginFdWaitGroup = fd_state.beginFdWaitGroup;
    pub const armFdWaitGroup = fd_state.armFdWaitGroup;
    pub const linkFdWaitRegistration = fd_state.linkFdWaitRegistration;
    pub const makePersistentRegistration = fd_state.makePersistentRegistration;
    pub const retirePersistentRegistration = fd_state.retirePersistentRegistration;
    pub const detachFdWaitGroup = fd_state.detachFdWaitGroup;
    pub const takeFdWaitGroupReadyBatch = fd_state.takeFdWaitGroupReadyBatch;
    pub const cancelFdWaitGroup = fd_state.cancelFdWaitGroup;
    pub const cancelFdWaitGroupsForThread = fd_state.cancelFdWaitGroupsForThread;
    pub const reclaimFdWaitStorage = fd_state.reclaimFdWaitStorage;
    pub const cancelFdWaitGroupsForOwner = fd_state.cancelFdWaitGroupsForOwner;
    pub const snapshotFdWaitGroups = fd_state.snapshotFdWaitGroups;
    pub const takeTaskReadableWaitersForPrincipal = fd_state.takeTaskReadableWaitersForPrincipal;
    pub const takeObjectReadableWaiters = fd_state.takeObjectReadableWaiters;
    pub const takeReadyIrqWaiters = fd_state.takeReadyIrqWaiters;
    pub const takeReadyTimerWaiters = fd_state.takeReadyTimerWaiters;
    pub const nextTimerWaiterDeadline = fd_state.nextTimerWaiterDeadline;
    pub const markTimerDeadlineDirty = fd_state.markTimerDeadlineDirty;
    pub const takeTimerDeadlineDirty = fd_state.takeTimerDeadlineDirty;
    pub const wakeIpcWaitersForSendFd = ipc_state.wakeIpcWaitersForSendFd;
    pub const noteIpcReceiverForFd = ipc_state.noteIpcReceiverForFd;
    pub const ipcReceiverHandoffHintForSendFd = ipc_state.ipcReceiverHandoffHintForSendFd;
    pub const takeIpcWritableWaitersForRecvFd = ipc_state.takeIpcWritableWaitersForRecvFd;
    pub const takeIpcChannelPeerCloseWaiters = ipc_state.takeIpcChannelPeerCloseWaiters;
    pub const ipcNotifyPeerForFd = ipc_state.ipcNotifyPeerForFd;
    pub const settleIpcPeerNotifyForFd = ipc_state.settleIpcPeerNotifyForFd;
    pub const consumeIpcNotifyForFd = ipc_state.consumeIpcNotifyForFd;
    pub const ipcNotifyWaiterForFd = ipc_state.ipcNotifyWaiterForFd;
    pub const registerIpcNotifyWaiterForFd = ipc_state.registerIpcNotifyWaiterForFd;
    pub const unregisterIpcNotifyWaiterForFd = ipc_state.unregisterIpcNotifyWaiterForFd;
    pub const ipcChannelNotifyWaiterSnapshot = ipc_state.ipcChannelNotifyWaiterSnapshot;
    pub const takeIpcChannelNotifyWaitersAfterClose = ipc_state.takeIpcChannelNotifyWaitersAfterClose;
    pub const wakeIpcPollWaitersForSendFd = ipc_state.wakeIpcPollWaitersForSendFd;
    pub const ipcRecvWakeOwnersForSendFd = ipc_state.ipcRecvWakeOwnersForSendFd;
    pub const ipcMessageQueueForRecv = ipc_state.ipcMessageQueueForRecv;
    pub const fdFreeCountFrom = ipc_state.fdFreeCountFrom;
    pub const validateIpcSendFds = ipc_state.validateIpcSendFds;
    pub const appendIpcSendFd = ipc_state.appendIpcSendFd;
    pub const closeMovedIpcSendFdsWithFreeList = ipc_state.closeMovedIpcSendFdsWithFreeList;
    pub const buildIpcMessage = ipc_state.buildIpcMessage;
    pub const enqueueIpcMessage = ipc_state.enqueueIpcMessage;
    pub const ipcSend = ipc_state.ipcSend;
    pub const ipcClaimCallReply = ipc_state.ipcClaimCallReply;
    pub const ipcFinishCallReply = ipc_state.ipcFinishCallReply;
    pub const releaseIpcCallReference = ipc_state.releaseIpcCallReference;
    pub const releaseIpcCallAuthority = ipc_state.releaseIpcCallAuthority;
    pub const ipcExtractReply = ipc_state.ipcExtractReply;
    pub const drainIpcCancellations = ipc_state.drainIpcCancellations;
    pub const takeIpcCancellationWritableWaiters = ipc_state.takeIpcCancellationWritableWaiters;
    pub const ipcCall = ipc_state.ipcCall;
    pub const ipcCreateCall = ipc_state.ipcCreateCall;
    pub const ensureIpcBlock = ipc_state.ensureIpcBlock;
    pub const registerIpcDirectReceive = ipc_state.registerIpcDirectReceive;
    pub const cancelIpcDirectReceivers = ipc_state.cancelIpcDirectReceivers;
    pub const closeIpcReceiveFd = ipc_state.closeIpcReceiveFd;
    pub const ipcTakeDirectReceiver = ipc_state.ipcTakeDirectReceiver;
    pub const ipcCancelCall = ipc_state.ipcCancelCall;
    pub const ipcInstallMessage = ipc_state.ipcInstallMessage;
    pub const ipcRecv = ipc_state.ipcRecv;
    pub const ipcRecvPendingCall = ipc_state.ipcRecvPendingCall;
    pub const ipcRecvWithWritableWake = ipc_state.ipcRecvWithWritableWake;
    pub const nextProcessCapacity = process_state.nextProcessCapacity;
    pub const ensureProcessCapacity = process_state.ensureProcessCapacity;
    pub const clearPrincipalTablesForReuse = process_state.clearPrincipalTablesForReuse;
    pub const createProcessDescriptor = process_state.createProcessDescriptor;
    pub const createProcessDescriptorWithCapacity = process_state.createProcessDescriptorWithCapacity;
    pub const createProcessDescriptorWithCapacityLimit = process_state.createProcessDescriptorWithCapacityLimit;
    pub const createProcessDescriptorWithCapacityLimitChecked = process_state.createProcessDescriptorWithCapacityLimitChecked;
    pub const createProcessDescriptorWithUserAddressSpaceChecked = process_state.createProcessDescriptorWithUserAddressSpaceChecked;
    pub const ensureProcessDescriptor = process_state.ensureProcessDescriptor;
    pub const processSignalPendingHintVa = process_state.processSignalPendingHintVa;
    pub const setProcessSignalPendingHintVa = process_state.setProcessSignalPendingHintVa;
    pub const clearProcessSignalPendingHintVa = process_state.clearProcessSignalPendingHintVa;
    pub const processCpuAccounting = process_state.processCpuAccounting;
    pub const setBootstrapOwner = process_state.setBootstrapOwner;
    pub const markProcessFaulted = process_state.markProcessFaulted;
    pub const markProcessExited = process_state.markProcessExited;
    pub const removeProcessDescriptor = process_state.removeProcessDescriptor;
    pub const clearPrincipalState = process_state.clearPrincipalState;
    pub const initPrincipalState = process_state.initPrincipalState;
    pub const initDynamicPrincipalState = process_state.initDynamicPrincipalState;
    // Constructors require fresh storage, not an initialized/live KernelState.
    // No live reset API exists until all owned storage can be safely reclaimed.
    pub const initPhase1InPlace = memory_state.initPhase1InPlace;
    pub const initFromDetectedRegionsInPlace = memory_state.initFromDetectedRegionsInPlace;
    pub const debugWriteField = memory_state.debugWriteField;
    pub const debugLogMemoryOwnership = memory_state.debugLogMemoryOwnership;
    pub const allocPhysicalPage = memory_state.allocPhysicalPage;
    pub const allocLowPhysicalPage = memory_state.allocLowPhysicalPage;
    pub const zeroAllocatedPage = memory_state.zeroAllocatedPage;
};

fn containsCapId(ids: []const u64, target: u64) bool {
    for (ids) |id| {
        if (id == target) return true;
    }
    return false;
}

test "ipc send wake owner scan follows channel receive side" {
    var state: KernelState = undefined;
    state.initPhase1InPlace();
    defer state.deinitPools();
    const sender = processPrincipalFromIndex(0).?;
    const receiver = processPrincipalFromIndex(1).?;
    const rights = FdRights{
        .inspect = true,
        .transfer = true,
        .wait = true,
        .poll = true,
        .close = true,
        .send = true,
        .recv = true,
    };
    const pair = try state.createIpcChannelPairFds(sender, rights, .{}, 16);
    const receiver_fd = try state.transferFd(sender, receiver, pair.b, 16, rights, .{}, .move);
    try std.testing.expect(receiver_fd >= 16);

    var owners: [8]PrincipalId = undefined;
    const count = try state.ipcRecvWakeOwnersForSendFd(sender, pair.a, owners[0..]);
    try std.testing.expectEqual(@as(usize, 1), count);
    try std.testing.expectEqual(receiver, owners[0]);
}

test "ipc send wake owner scan includes endpoint receiver" {
    var state: KernelState = undefined;
    state.initPhase1InPlace();
    defer state.deinitPools();
    const owner = processPrincipalFromIndex(0).?;
    const rights = FdRights{
        .inspect = true,
        .wait = true,
        .poll = true,
        .close = true,
        .send = true,
        .recv = true,
    };
    const endpoint = try state.createIpcEndpointFd(owner, rights, .{}, 16);

    var owners: [8]PrincipalId = undefined;
    const count = try state.ipcRecvWakeOwnersForSendFd(owner, endpoint, owners[0..]);
    try std.testing.expectEqual(@as(usize, 1), count);
    try std.testing.expectEqual(owner, owners[0]);
}

test "mmapFdIntoProcess installs vmo fd into target vma table" {
    var state: KernelState = undefined;
    state.initPhase1InPlace();
    defer state.deinitPools();
    const source = processPrincipalFromIndex(0).?;
    const target = processPrincipalFromIndex(1).?;
    const vmo_fd = try state.createAnonymousVmoFd(source, native_page_size, .{
        .inspect = true,
        .close = true,
        .map_read = true,
        .map_exec = true,
    }, .{}, 16);

    const mapped = try state.mmapFdIntoProcess(
        source,
        vmo_fd,
        target,
        0x400000,
        native_page_size,
        .{ .read = true, .exec = true },
        .{ .fixed = true, .shared = true },
        0,
    );
    try std.testing.expectEqual(@as(u64, 0x400000), mapped);

    const vma = state.vmaEntryConst(target, 0x400000) orelse return error.TestExpectedEqual;
    try std.testing.expectEqual(native_page_size, vma.size_bytes);
    try std.testing.expect(vma.prot.read);
    try std.testing.expect(vma.prot.exec);
    try std.testing.expect(!vma.prot.write);
    try std.testing.expect(vma.flags.fixed);
    try std.testing.expect(vma.flags.shared);
}

pub const BackingRef = types.BackingRef;
pub const BackingStore = types.backing_index.Store;
pub const backing_index = types.backing_index;

pub fn useBackingPmmForTest(free_list: *types.FreePageList) void {
    if (!@import("builtin").is_test) @compileError("test-only backing allocator");
    types.backing_index.test_allocator = @import("memory/identity_allocator.zig").allocator(free_list);
}
