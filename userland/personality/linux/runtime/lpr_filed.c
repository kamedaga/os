#include "lpr_filed_internal.h"

__attribute__((visibility("hidden")))
void *memset(void *dst, int c, size_t n)
{
    return lpr_memset(dst, c, n);
}

__attribute__((visibility("hidden")))
void *memcpy(void *dst, const void *src, size_t n)
{
    return lpr_memcpy(dst, src, n);
}

__attribute__((visibility("hidden")))
int memcmp(const void *a, const void *b, size_t n)
{
    return lpr_memcmp(a, b, n);
}

__attribute__((visibility("hidden")))
void *memchr(const void *bytes, int value, size_t n)
{
    const unsigned char *p = bytes;
    for (size_t i = 0; i < n; ++i)
        if (p[i] == (unsigned char)value) return (void *)(p + i);
    return 0;
}

lpr_state_t lpr_state = {
    .thread_count = 1,
    .filed_rpc = {
        .client_fd = -1,
        .request_id = 0x4c505246494c4501ull,
    },
    .termd_rpc = {
        .request_id = 0x4c50525445524d01ull,
    },
    .netd_rpc = {
        .request_id = 0x4c50524e45544401ull,
        .next_ephemeral_port = 49152u,
    },
};

/* The sole live thread's slot is stable until fork or a thread-count
 * transition. Those paths clear this before publishing count==1 again. */
lpr_signal_thread_state_t *lpr_single_thread_signal_state;
uintptr_t lpr_entry_single_stack_top;

lpr_signal_thread_state_t *lpr_signal_thread_state_single_cached(void)
{
    return __atomic_load_n(&lpr_single_thread_signal_state, __ATOMIC_ACQUIRE);
}

void lpr_signal_thread_state_single_publish(lpr_signal_thread_state_t *state)
{
    __atomic_store_n(&lpr_single_thread_signal_state, state, __ATOMIC_RELEASE);
}

void lpr_signal_thread_state_single_invalidate(void)
{
    /* Clear private-stack identity too, before any transition publishes a sole
     * survivor. Retained thread capabilities still own/reclaim the stacks. */
    __atomic_store_n(&lpr_entry_single_stack_top, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&lpr_single_thread_signal_state, 0, __ATOMIC_RELEASE);
}

static _Noreturn void lpr_signal_thread_state_exhausted(void)
{
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 127u);
    for (;;) {
    }
}

_Static_assert(
    sizeof(lpr_signal_thread_chunk_t) <= 4096u,
    "signal thread chunk must fit in one page");

static uint32_t lpr_signal_thread_tid(void)
{
    const int64_t raw_tid = lpr_linux_gettid();
    if (raw_tid <= 0 || raw_tid > UINT32_MAX) {
        lpr_signal_thread_state_exhausted();
    }
    return (uint32_t)raw_tid;
}

static void lpr_signal_thread_consume_start_reservation(void)
{
    uint32_t reservations = __atomic_load_n(
        &lpr_state.signal.start_reservations,
        __ATOMIC_ACQUIRE);
    while (reservations != 0u && !__atomic_compare_exchange_n(
        &lpr_state.signal.start_reservations,
        &reservations,
        reservations - 1u,
        0,
        __ATOMIC_ACQ_REL,
        __ATOMIC_ACQUIRE))
    {
    }
}

static lpr_signal_thread_slot_t *lpr_signal_thread_scan_slots(
    lpr_signal_thread_slot_t *slots,
    uint32_t slot_count,
    uint32_t tid,
    int claim_empty)
{
    const uint32_t first = (tid * 2654435761u) % slot_count;
    for (uint32_t distance = 0; distance < slot_count; ++distance) {
        lpr_signal_thread_slot_t *slot = &slots[(first + distance) % slot_count];
        uint32_t owner = __atomic_load_n(&slot->tid, __ATOMIC_ACQUIRE);
        if (owner == tid) {
            return slot;
        }
        if (claim_empty && owner == 0u && __atomic_compare_exchange_n(
                &slot->tid,
                &owner,
                tid,
                0,
                __ATOMIC_ACQ_REL,
                __ATOMIC_ACQUIRE))
        {
            lpr_signal_thread_consume_start_reservation();
            return slot;
        }
    }
    return 0;
}

static lpr_signal_thread_slot_t *lpr_signal_thread_slot_for_tid(
    uint32_t tid,
    int claim_empty)
{
    lpr_signal_thread_slot_t *slot = lpr_signal_thread_scan_slots(
        lpr_state.signal.threads,
        LPR_SIGNAL_THREAD_SLOT_COUNT,
        tid,
        0);
    if (slot != 0) {
        return slot;
    }
    for (lpr_signal_thread_chunk_t *chunk = __atomic_load_n(
             &lpr_state.signal.overflow_head,
             __ATOMIC_ACQUIRE);
         chunk != 0;
         chunk = __atomic_load_n(&chunk->next, __ATOMIC_ACQUIRE))
    {
        slot = lpr_signal_thread_scan_slots(
            chunk->slots,
            LPR_SIGNAL_THREAD_CHUNK_SLOT_COUNT,
            tid,
            0);
        if (slot != 0) {
            return slot;
        }
    }
    if (!claim_empty) {
        return 0;
    }
    slot = lpr_signal_thread_scan_slots(
        lpr_state.signal.threads,
        LPR_SIGNAL_THREAD_SLOT_COUNT,
        tid,
        1);
    if (slot != 0) {
        return slot;
    }
    for (lpr_signal_thread_chunk_t *chunk = __atomic_load_n(
             &lpr_state.signal.overflow_head,
             __ATOMIC_ACQUIRE);
         chunk != 0;
         chunk = __atomic_load_n(&chunk->next, __ATOMIC_ACQUIRE))
    {
        slot = lpr_signal_thread_scan_slots(
            chunk->slots,
            LPR_SIGNAL_THREAD_CHUNK_SLOT_COUNT,
            tid,
            1);
        if (slot != 0) {
            return slot;
        }
    }
    return 0;
}

static uint32_t lpr_signal_thread_free_slot_count(void)
{
    uint32_t count = 0;
    for (uint32_t index = 0; index < LPR_SIGNAL_THREAD_SLOT_COUNT; ++index) {
        if (__atomic_load_n(
                &lpr_state.signal.threads[index].tid,
                __ATOMIC_ACQUIRE) == 0u)
        {
            ++count;
        }
    }
    for (lpr_signal_thread_chunk_t *chunk = __atomic_load_n(
             &lpr_state.signal.overflow_head,
             __ATOMIC_ACQUIRE);
         chunk != 0;
         chunk = __atomic_load_n(&chunk->next, __ATOMIC_ACQUIRE))
    {
        for (uint32_t index = 0;
             index < LPR_SIGNAL_THREAD_CHUNK_SLOT_COUNT;
             ++index)
        {
            if (__atomic_load_n(&chunk->slots[index].tid, __ATOMIC_ACQUIRE) == 0u) {
                ++count;
            }
        }
    }
    return count;
}

static int lpr_signal_thread_grow_locked(void)
{
    const int64_t mapped = lpr_pacha_syscall6(
        PACHAOS_SYSCALL_MMAP,
        0,
        0,
        4096u,
        PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
        PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS,
        0);
    if (mapped < 4096) {
        return (int)lpr_pacha_status_to_errno(mapped);
    }
    lpr_signal_thread_chunk_t *chunk =
        (lpr_signal_thread_chunk_t *)(uintptr_t)mapped;
    lpr_memset(chunk, 0, 4096u);
    /* Frames cache state pointers, so published chunks never move or unmap. */
    chunk->next = __atomic_load_n(
        &lpr_state.signal.overflow_head,
        __ATOMIC_ACQUIRE);
    __atomic_store_n(
        &lpr_state.signal.overflow_head,
        chunk,
        __ATOMIC_RELEASE);
    return 0;
}

int lpr_signal_thread_reserve_start(void)
{
    /* A new native thread may receive an async signal before its bootstrap
     * runs.  Reserve aggregate free capacity in the parent so that path only
     * needs a lock-free slot claim and never allocates from a signal frame. */
    lpr_state_lock(&lpr_state.signal.grow_lock_word);
    uint32_t reservations = __atomic_load_n(
        &lpr_state.signal.start_reservations,
        __ATOMIC_ACQUIRE);
    while (lpr_signal_thread_free_slot_count() <= reservations) {
        const int status = lpr_signal_thread_grow_locked();
        if (status != 0) {
            lpr_state_unlock(&lpr_state.signal.grow_lock_word);
            return status;
        }
        reservations = __atomic_load_n(
            &lpr_state.signal.start_reservations,
            __ATOMIC_ACQUIRE);
    }
    (void)__atomic_add_fetch(
        &lpr_state.signal.start_reservations,
        1u,
        __ATOMIC_RELEASE);
    lpr_state_unlock(&lpr_state.signal.grow_lock_word);
    return 0;
}

void lpr_signal_thread_release_start_reservation(void)
{
    lpr_signal_thread_consume_start_reservation();
}

void lpr_signal_thread_state_prepare_current(void)
{
    const uint32_t tid = lpr_signal_thread_tid();
    if (lpr_signal_thread_slot_for_tid(tid, 1) != 0) {
        return;
    }
    lpr_state_lock(&lpr_state.signal.grow_lock_word);
    while (lpr_signal_thread_slot_for_tid(tid, 1) == 0) {
        if (lpr_signal_thread_grow_locked() != 0) {
            lpr_state_unlock(&lpr_state.signal.grow_lock_word);
            lpr_signal_thread_state_exhausted();
        }
    }
    lpr_state_unlock(&lpr_state.signal.grow_lock_word);
}

static lpr_signal_thread_slot_t *lpr_signal_thread_slot_current(void)
{
    /* This is also used by lpr_async_signal_entry: scan and claim only.  All
     * growth happens before signal registration or before THREAD_START. */
    const uint32_t tid = lpr_signal_thread_tid();
    lpr_signal_thread_slot_t *slot =
        lpr_signal_thread_slot_for_tid(tid, 1);
    if (slot == 0) {
        lpr_signal_thread_state_exhausted();
    }
    return slot;
}

lpr_signal_thread_state_t *lpr_signal_thread_state_current(void)
{
    const struct lpr_linux_user_frame *frame = lpr_current_linux_user_frame();
    if (frame != 0 && frame->runtime_signal_state != 0) {
        return (lpr_signal_thread_state_t *)(uintptr_t)frame->runtime_signal_state;
    }
    lpr_signal_thread_state_t *state = &lpr_signal_thread_slot_current()->state;
    if (frame != 0) {
        ((struct lpr_linux_user_frame *)frame)->runtime_signal_state =
            (uint64_t)(uintptr_t)state;
    }
    return state;
}

void lpr_signal_thread_state_release_current(void)
{
    /* Prevent a reusable slot from being observed by another signal handler
     * while the old owner is between this point and THREAD_EXIT. */
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
        PACHAOS_PROCESS_SIGNAL_CTL_SET_MASK,
        UINT64_MAX);
    lpr_signal_thread_slot_t *slot = lpr_signal_thread_slot_current();
    if (slot->state.native_pending_hint_active) {
        /* A late signal publication can only set a stale 1 after this
         * unregister; the slot remains mapped until process teardown. */
        (void)lpr_pacha_syscall2(
            PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
            PACHAOS_PROCESS_SIGNAL_CTL_SET_THREAD_PENDING_HINT, 0);
        slot->state.native_pending_hint_active = 0;
    }
    lpr_linux_fault_runtime_destroy();
    /* Clears the state and frees the slot under the seccomp lock, so a
     * TSYNC never gives a chain to a slot between those two steps. */
    lpr_seccomp_thread_retire(&slot->state, &slot->tid);
}

void lpr_signal_thread_for_each(
    void (*visit)(lpr_signal_thread_state_t *state, uint32_t tid, void *context),
    void *context)
{
    for (unsigned i = 0; i < LPR_SIGNAL_THREAD_SLOT_COUNT; ++i) {
        lpr_signal_thread_slot_t *slot = &lpr_state.signal.threads[i];
        const uint32_t tid = __atomic_load_n(&slot->tid, __ATOMIC_ACQUIRE);
        if (tid != 0) visit(&slot->state, tid, context);
    }
    for (lpr_signal_thread_chunk_t *chunk = __atomic_load_n(
             &lpr_state.signal.overflow_head, __ATOMIC_ACQUIRE);
         chunk != 0;
         chunk = __atomic_load_n(&chunk->next, __ATOMIC_ACQUIRE))
    {
        for (unsigned i = 0; i < LPR_SIGNAL_THREAD_CHUNK_SLOT_COUNT; ++i) {
            lpr_signal_thread_slot_t *slot = &chunk->slots[i];
            const uint32_t tid = __atomic_load_n(&slot->tid, __ATOMIC_ACQUIRE);
            if (tid != 0) visit(&slot->state, tid, context);
        }
    }
}

/* The forking thread's slot, recorded in the parent just before the native
 * copy. The child's thread has another native TID (the kernel's thread
 * index), so a lookup by TID cannot name the copy of that slot; its seccomp
 * state, which fork must keep, is taken from here. */
static lpr_signal_thread_state_t *lpr_fork_parent_signal_state;

void lpr_signal_thread_state_fork_prepare(void)
{
    lpr_fork_parent_signal_state = lpr_signal_thread_state_current();
}

void lpr_signal_thread_state_after_fork_child(void)
{
    lpr_signal_thread_state_t *parent = lpr_fork_parent_signal_state;
    if (parent == 0) lpr_signal_thread_state_exhausted();
    lpr_fork_parent_signal_state = 0;
    lpr_seccomp_after_fork_child(parent);
    const uint32_t seccomp_mode = parent->seccomp_mode;
    const struct lpr_seccomp_filter *seccomp_filter = parent->seccomp_filter;
    lpr_signal_thread_state_t inherited;
    lpr_memcpy(
        &inherited,
        lpr_signal_thread_state_current(),
        sizeof(inherited));
    // The parent held this registry lock across native clone. Only this
    // thread survives here, so the copied locked word has no surviving owner.
    lpr_state.signal.fault_registry_lock = 0;
    // Native fork copies VMAs but not sibling threads. Retire their dedicated
    // fault stacks before clearing slot metadata; the caller's stack is reused
    // after registering the child's fresh native thread.
    for (unsigned i = 0; i < sizeof(lpr_state.signal.threads) / sizeof(lpr_state.signal.threads[0]); ++i) {
        uint64_t stack = lpr_state.signal.threads[i].state.fault_stack;
        if (stack && stack != inherited.fault_stack)
            if (lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, stack, LPR_SIGNAL_FAULT_STACK_BYTES)) {
                (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
                for (;;) {}
            }
    }
    for (lpr_signal_thread_chunk_t *chunk = __atomic_load_n(&lpr_state.signal.overflow_head, __ATOMIC_ACQUIRE);
         chunk; chunk = __atomic_load_n(&chunk->next, __ATOMIC_ACQUIRE))
        for (unsigned i = 0; i < LPR_SIGNAL_THREAD_CHUNK_SLOT_COUNT; ++i) {
            uint64_t stack = chunk->slots[i].state.fault_stack;
            if (stack && stack != inherited.fault_stack)
                if (lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, stack, LPR_SIGNAL_FAULT_STACK_BYTES)) {
                    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
                    for (;;) {}
                }
        }
    inherited.fault_registered = 0;
    inherited.async_registered = 0;
    lpr_state.signal.grow_lock_word = 0;
    __atomic_store_n(
        &lpr_state.signal.signalfd_pending_mask,
        0u,
        __ATOMIC_RELEASE);
    __atomic_store_n(
        &lpr_state.signal.start_reservations,
        0u,
        __ATOMIC_RELEASE);
    lpr_memset(lpr_state.signal.threads, 0, sizeof(lpr_state.signal.threads));
    for (lpr_signal_thread_chunk_t *chunk = __atomic_load_n(
             &lpr_state.signal.overflow_head,
             __ATOMIC_ACQUIRE);
         chunk != 0;
         chunk = __atomic_load_n(&chunk->next, __ATOMIC_ACQUIRE))
    {
        lpr_memset(chunk->slots, 0, sizeof(chunk->slots));
    }
    lpr_signal_thread_state_t *current = &lpr_signal_thread_slot_current()->state;
    lpr_memcpy(current, &inherited, sizeof(*current));
    current->pending_mask = 0;
    current->wait_restore_mask = 0;
    current->wait_restore_mask_active = 0;
    current->sigwait_active = 0;
    current->sigwait_set = 0;
    current->sigwait_info = 0;
    current->sigwait_deadline_ns = 0;
    current->sigwait_deadline_finite = 0;
    current->dispatching = 0;
    /* The chain the forking thread held its reference to (kept above). */
    current->seccomp_mode = seccomp_mode;
    current->seccomp_filter = seccomp_filter;
    current->seccomp_exiting = 0;
    const struct lpr_linux_user_frame *frame = lpr_current_linux_user_frame();
    if (frame != 0) {
        ((struct lpr_linux_user_frame *)frame)->runtime_signal_state =
            (uint64_t)(uintptr_t)current;
    }
}
