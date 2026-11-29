#include "lpr_epoll.h"

#include "lpr_filed_internal.h"
#include "lpr_fd/allocate.h"
#include "lpr_unix/poll.h"

#define LPR_EPOLL_INSTANCE_BYTES 8192ull /* Preserve 127 interests with progress stamps. */
#define LPR_EPOLL_INSTANCE_MAGIC 0x314c4c4f5045504cull

#define LPR_EPOLL_CLOEXEC 02000000u
#define LPR_EPOLLIN 0x0001u
#define LPR_EPOLLOUT 0x0004u
#define LPR_EPOLLERR 0x0008u
#define LPR_EPOLLHUP 0x0010u
#define LPR_EPOLLRDHUP 0x2000u
#define LPR_EPOLLEXCLUSIVE (1u << 28)
#define LPR_EPOLLWAKEUP (1u << 29)
#define LPR_EPOLLONESHOT (1u << 30)
#define LPR_EPOLLET (1u << 31)

#define LPR_EPOLL_CTL_ADD 1u
#define LPR_EPOLL_CTL_DEL 2u
#define LPR_EPOLL_CTL_MOD 3u

#define LPR_EPOLL_READY_BITS \
    (LPR_EPOLLIN | LPR_EPOLLOUT | LPR_EPOLLERR | LPR_EPOLLHUP | LPR_EPOLLRDHUP)
#define LPR_EPOLL_STATE_READY_MASK 0x0000ffffu
#define LPR_EPOLL_STATE_PENDING_SHIFT 16u
#define LPR_EPOLL_STATE_PENDING_MASK 0x7fff0000u
#define LPR_EPOLL_STATE_ONESHOT_DISABLED 0x80000000u

#define LPR_USER_LOW_GUARD_END 4096ull
#define LPR_USER_CANONICAL_END 0x0000800000000000ull

typedef struct lpr_linux_epoll_event {
    uint32_t events;
    uint64_t data;
} __attribute__((packed)) lpr_linux_epoll_event_t;

typedef struct lpr_linux_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
} lpr_linux_pollfd_t;

typedef struct lpr_epoll_interest {
    uint32_t target_fd;
    uint32_t target_ofd_index;
    uint64_t target_generation;
    uint32_t events;
    uint32_t state;
    uint64_t data;
    struct unix_poll_sequence unix_sequence;
} lpr_epoll_interest_t;

typedef struct lpr_epoll_instance {
    uint64_t magic;
    uint64_t generation;
    uint32_t count;
    uint32_t capacity;
    uint64_t scan_cursor;
    lpr_epoll_interest_t interests[];
} lpr_epoll_instance_t;

enum {
    LPR_EPOLL_MAX_INTERESTS =
        (LPR_EPOLL_INSTANCE_BYTES - sizeof(lpr_epoll_instance_t)) /
        sizeof(lpr_epoll_interest_t),
};

typedef struct lpr_epoll_snapshot {
    int32_t fd;
    uint8_t kind;
    uint8_t local_poll;
    uint16_t interest_index;
    uint64_t instance_generation;
    uint32_t target_ofd_index;
    uint32_t registered_fd;
    uint64_t target_generation;
    uint32_t events;
    uint32_t observed_state;
    uint64_t data;
    struct unix_poll_sequence unix_sequence;
} lpr_epoll_snapshot_t;

static int lpr_epoll_user_range_plausible(uint64_t ptr, uint64_t bytes)
{
    if (bytes == 0) {
        return 1;
    }
    if (ptr < LPR_USER_LOW_GUARD_END || ptr > UINT64_MAX - (bytes - 1u)) {
        return 0;
    }
    const uint64_t end = ptr + bytes - 1u;
    return ptr < LPR_USER_CANONICAL_END && end < LPR_USER_CANONICAL_END;
}

static lpr_epoll_instance_t *lpr_epoll_instance_for_object(lpr_ofd_t *object)
{
    if (object == 0 ||
        lpr_ofd_ops_id(object) != LPR_FD_OPS_EPOLL ||
        ((lpr_epoll_backend_t *)lpr_backend_state_from_ofd(object))->instance < LPR_USER_LOW_GUARD_END ||
        ((lpr_epoll_backend_t *)lpr_backend_state_from_ofd(object))->map_bytes != LPR_EPOLL_INSTANCE_BYTES)
    {
        return 0;
    }
    lpr_epoll_instance_t *instance =
        (lpr_epoll_instance_t *)(uintptr_t)((lpr_epoll_backend_t *)lpr_backend_state_from_ofd(object))->instance;
    if (instance->magic != LPR_EPOLL_INSTANCE_MAGIC ||
        instance->capacity != LPR_EPOLL_MAX_INTERESTS ||
        instance->count > instance->capacity)
    {
        return 0;
    }
    return instance;
}

static void lpr_epoll_remove_interest(lpr_epoll_instance_t *instance, uint32_t index)
{
    if (instance == 0 || index >= instance->count) {
        return;
    }
    for (uint32_t i = index + 1u; i < instance->count; i++) {
        instance->interests[i - 1u] = instance->interests[i];
    }
    instance->count--;
    lpr_memset(&instance->interests[instance->count], 0, sizeof(instance->interests[0]));
    instance->generation++;
}

int lpr_linux_epoll_fd_active(uint64_t fd)
{
    return lpr_epoll_backend(fd) != 0;
}

int64_t lpr_linux_epoll_create(uint64_t size)
{
    /* Linux retains the positive int size check but no longer uses the hint.
     * The legacy call creates a descriptor without close-on-exec. */
    if ((int32_t)size <= 0) {
        return -LPR_LINUX_EINVAL;
    }
    return lpr_linux_epoll_create1(0);
}

int64_t lpr_linux_epoll_create1(uint64_t flags)
{
    if ((flags & ~((uint64_t)LPR_EPOLL_CLOEXEC)) != 0) {
        return -LPR_LINUX_EINVAL;
    }
    const int64_t mapped = lpr_pacha_syscall6(
        PACHAOS_SYSCALL_MMAP,
        0,
        0,
        LPR_EPOLL_INSTANCE_BYTES,
        PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
        PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS,
        0);
    if (mapped < (int64_t)LPR_USER_LOW_GUARD_END) {
        return lpr_pacha_status_to_errno(mapped);
    }
    lpr_epoll_instance_t *instance = (lpr_epoll_instance_t *)(uintptr_t)mapped;
    lpr_memset(instance, 0, LPR_EPOLL_INSTANCE_BYTES);
    instance->magic = LPR_EPOLL_INSTANCE_MAGIC;
    instance->generation = 1;
    instance->capacity = LPR_EPOLL_MAX_INTERESTS;

    pacha_fd_t wait_fd = -1;
    pacha_fd_t notify_fd = -1;
    const int pair_status = lpr_native_wait_pair(&wait_fd, &notify_fd);
    if (pair_status != 0) {
        (void)lpr_pacha_syscall2(
            PACHAOS_SYSCALL_MUNMAP,
            (uint64_t)(uintptr_t)instance,
            LPR_EPOLL_INSTANCE_BYTES);
        return pair_status;
    }

    const lpr_epoll_backend_t record = {
        .active = 1, .flags = (uint32_t)flags,
        .instance = (uint64_t)(uintptr_t)instance,
        .map_bytes = LPR_EPOLL_INSTANCE_BYTES,
        .wait_fd.raw = wait_fd, .notify_fd.raw = notify_fd,
    };
    const int fd = lpr_fd_alloc_state(LPR_FD_OPS_EPOLL, flags,
        LPR_EPOLL_INSTANCE_BYTES, &record, sizeof(record));
    if (fd < 0) {
        (void)lpr_close_native_fd_if_open((uint64_t)wait_fd);
        (void)lpr_close_native_fd_if_open((uint64_t)notify_fd);
        (void)lpr_pacha_syscall2(
            PACHAOS_SYSCALL_MUNMAP,
            (uint64_t)(uintptr_t)instance,
            LPR_EPOLL_INSTANCE_BYTES);
        return fd;
    }
    return fd;
}

static void lpr_epoll_notify_native(pacha_fd_t notify_fd)
{
    if (notify_fd < 16) return;
    const struct pacha_ipc_msg message = {0};
    (void)lpr_ipc_message(PACHAOS_SYSCALL_IPC_SEND, (uint64_t)notify_fd, (uint64_t)(uintptr_t)((uint64_t)(uintptr_t)&message), 0, 0, 0, 0);
}

static int lpr_epoll_interest_matches(
    const lpr_epoll_interest_t *interest,
    uint32_t target_fd,
    uint32_t target_ofd_index,
    uint64_t target_generation)
{
    return interest->target_fd == target_fd &&
        interest->target_ofd_index == target_ofd_index &&
        interest->target_generation == target_generation;
}

static int lpr_epoll_reaches_unlocked(
    uint32_t ofd_index,
    uint32_t wanted_ofd_index,
    uint32_t depth)
{
    if (ofd_index == wanted_ofd_index) {
        return 1;
    }
    if (ofd_index >= lpr_control_fd_table.ofd_count ||
        depth >= lpr_control_fd_table.ofd_count)
    {
        return 0;
    }
    lpr_ofd_t *object = &lpr_control_fd_table.ofds[ofd_index];
    lpr_epoll_instance_t *instance = lpr_epoll_instance_for_object(object);
    if (instance == 0) {
        return 0;
    }
    for (uint32_t i = 0; i < instance->count; i++) {
        const lpr_epoll_interest_t *interest = &instance->interests[i];
        if (interest->target_ofd_index >= lpr_control_fd_table.ofd_count) {
            continue;
        }
        const lpr_ofd_t *target =
            &lpr_control_fd_table.ofds[interest->target_ofd_index];
        if (!target->active || target->generation != interest->target_generation ||
            lpr_ofd_ops_id(target) != LPR_FD_OPS_EPOLL)
        {
            continue;
        }
        if (lpr_epoll_reaches_unlocked(
                interest->target_ofd_index,
                wanted_ofd_index,
                depth + 1u))
        {
            return 1;
        }
    }
    return 0;
}

int64_t lpr_linux_epoll_ctl(uint64_t epfd_raw, uint64_t op, uint64_t fd_raw, uint64_t event_raw)
{
    if (epfd_raw > LPR_LINUX_FD_MAX || fd_raw > LPR_LINUX_FD_MAX) {
        return -LPR_LINUX_EBADF;
    }
    if (op != LPR_EPOLL_CTL_ADD && op != LPR_EPOLL_CTL_MOD && op != LPR_EPOLL_CTL_DEL) {
        return -LPR_LINUX_EINVAL;
    }
    if (epfd_raw == fd_raw) {
        return -LPR_LINUX_EINVAL;
    }

    lpr_linux_epoll_event_t event;
    lpr_memset(&event, 0, sizeof(event));
    if (op != LPR_EPOLL_CTL_DEL) {
        if (!lpr_epoll_user_range_plausible(event_raw, sizeof(event))) {
            return -LPR_LINUX_EFAULT;
        }
        lpr_memcpy(&event, (const void *)(uintptr_t)event_raw, sizeof(event));
        if ((event.events & LPR_EPOLLEXCLUSIVE) != 0) {
            return -LPR_LINUX_EINVAL;
        }
        event.events &= ~LPR_EPOLLWAKEUP;
    }

    const uint32_t epfd = (uint32_t)epfd_raw;
    const uint32_t fd = (uint32_t)fd_raw;
    lpr_fd_arrays_init();
    lpr_fd_table_lock(&lpr_control_fd_table);
    if (epfd >= lpr_control_fd_table.entry_count ||
        !lpr_control_fd_table.entries[epfd].active)
    {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EBADF;
    }
    lpr_fd_entry_t *epoll_slot = &lpr_control_fd_table.entries[epfd];
    if (epoll_slot->ofd_index >= lpr_control_fd_table.ofd_count) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EBADF;
    }
    lpr_ofd_t *epoll_object = &lpr_control_fd_table.ofds[epoll_slot->ofd_index];
    lpr_epoll_instance_t *instance = lpr_epoll_instance_for_object(epoll_object);
    if (instance == 0) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return epoll_object->active ? -LPR_LINUX_EINVAL : -LPR_LINUX_EBADF;
    }
    if (fd >= lpr_control_fd_table.entry_count || !lpr_control_fd_table.entries[fd].active) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EBADF;
    }
    const lpr_fd_entry_t *target_slot = &lpr_control_fd_table.entries[fd];
    if (target_slot->ofd_index >= lpr_control_fd_table.ofd_count) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EBADF;
    }
    const lpr_ofd_t *target = &lpr_control_fd_table.ofds[target_slot->ofd_index];
    if (!target->active) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EBADF;
    }
    if (lpr_ofd_ops_id(target) != LPR_FD_OPS_CGROUP &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_FILED &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_PIPE &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_SOCKET &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_UNIX &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_EVENT &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_TTY &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_DRM &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_INPUT &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_AUDIO &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_SYNC_FILE &&
        lpr_ofd_ops_id(target) != LPR_FD_OPS_EPOLL)
    {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EPERM;
    }

    uint32_t found = instance->count;
    for (uint32_t i = 0; i < instance->count; i++) {
        if (lpr_epoll_interest_matches(
                &instance->interests[i],
                fd,
                target_slot->ofd_index,
                target->generation))
        {
            found = i;
            break;
        }
    }
    if (op == LPR_EPOLL_CTL_ADD) {
        if (found != instance->count) {
            lpr_fd_table_unlock(&lpr_control_fd_table);
            return -LPR_LINUX_EEXIST;
        }
        if (lpr_ofd_ops_id(target) == LPR_FD_OPS_EPOLL &&
            lpr_epoll_reaches_unlocked(
                target_slot->ofd_index,
                epoll_slot->ofd_index,
                0))
        {
            lpr_fd_table_unlock(&lpr_control_fd_table);
            return -LPR_LINUX_ELOOP;
        }
        if (instance->count >= instance->capacity) {
            lpr_fd_table_unlock(&lpr_control_fd_table);
            return -LPR_LINUX_ENOSPC;
        }
        lpr_epoll_interest_t *interest = &instance->interests[instance->count++];
        lpr_memset(interest, 0, sizeof(*interest));
        interest->target_fd = fd;
        interest->target_ofd_index = target_slot->ofd_index;
        interest->target_generation = target->generation;
        interest->events = event.events;
        interest->data = event.data;
        instance->generation++;
        const pacha_fd_t notify_fd =
            ((lpr_epoll_backend_t *)lpr_backend_state_from_ofd(epoll_object))->notify_fd.raw;
        lpr_fd_table_unlock(&lpr_control_fd_table);
        lpr_epoll_notify_native(notify_fd);
        return 0;
    }
    if (found == instance->count) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_ENOENT;
    }
    if (op == LPR_EPOLL_CTL_DEL) {
        lpr_epoll_remove_interest(instance, found);
    } else {
        instance->interests[found].events = event.events;
        /* MOD is the Linux re-arm operation for both ET and ONESHOT.  Forget
         * the previously observed level so an already-ready target produces
         * a fresh event under the new registration. */
        instance->interests[found].state = 0;
        instance->interests[found].data = event.data;
        instance->generation++;
    }
    const pacha_fd_t notify_fd =
        ((lpr_epoll_backend_t *)lpr_backend_state_from_ofd(epoll_object))->notify_fd.raw;
    lpr_fd_table_unlock(&lpr_control_fd_table);
    lpr_epoll_notify_native(notify_fd);
    return 0;
}

static int lpr_epoll_resolve_target_fd_unlocked(const lpr_epoll_interest_t *interest)
{
    if (interest->target_ofd_index >= lpr_control_fd_table.ofd_count) {
        return -1;
    }
    const lpr_ofd_t *target =
        &lpr_control_fd_table.ofds[interest->target_ofd_index];
    if (!target->active || target->generation != interest->target_generation) {
        return -1;
    }
    if (interest->target_fd < lpr_control_fd_table.entry_count) {
        const lpr_fd_entry_t *slot =
            &lpr_control_fd_table.entries[interest->target_fd];
        if (slot->active && slot->ofd_index == interest->target_ofd_index) {
            return (int)interest->target_fd;
        }
    }
    for (uint32_t fd = 0; fd < lpr_control_fd_table.entry_count; fd++) {
        const lpr_fd_entry_t *slot = &lpr_control_fd_table.entries[fd];
        if (slot->active && slot->ofd_index == interest->target_ofd_index) {
            return (int)fd;
        }
    }
    return -1;
}

typedef struct lpr_epoll_snapshot_epoch {
    uint32_t ofd_index;
    uint64_t ofd_generation;
    uint64_t instance_generation;
} lpr_epoll_snapshot_epoch_t;

/* A watched descriptor may close after graph construction but before native
 * wait admission. Its native capability can then be gone. Only a changed
 * interest set on the SAME epoll OFD justifies rebuilding that stale graph;
 * an unchanged set, closed root or reused root FD must keep its real error. */
static int lpr_epoll_wait_should_retry(uint32_t epfd,
    const lpr_epoll_snapshot_epoch_t *epoch, int64_t result)
{
    if (result != -LPR_LINUX_EBADF && result != -LPR_LINUX_EINVAL) return 0;
    int changed = 0;
    lpr_fd_table_lock(&lpr_control_fd_table);
    if (epfd < lpr_control_fd_table.entry_count) {
        const lpr_fd_entry_t *entry = &lpr_control_fd_table.entries[epfd];
        if (entry->active && entry->ofd_index == epoch->ofd_index &&
            entry->ofd_generation == epoch->ofd_generation &&
            entry->ofd_index < lpr_control_fd_table.ofd_count) {
            lpr_epoll_instance_t *instance = lpr_epoll_instance_for_object(
                &lpr_control_fd_table.ofds[entry->ofd_index]);
            changed = instance && instance->generation != epoch->instance_generation;
        }
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);
    return changed;
}

static int64_t lpr_epoll_snapshot(
    uint32_t epfd,
    lpr_epoll_snapshot_t *snapshot,
    uint32_t *out_count, lpr_epoll_snapshot_epoch_t *epoch)
{
    *out_count = 0;
    lpr_fd_table_lock(&lpr_control_fd_table);
    if (epfd >= lpr_control_fd_table.entry_count ||
        !lpr_control_fd_table.entries[epfd].active)
    {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EBADF;
    }
    const lpr_fd_entry_t *slot = &lpr_control_fd_table.entries[epfd];
    if (slot->ofd_index >= lpr_control_fd_table.ofd_count) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EBADF;
    }
    lpr_ofd_t *object = &lpr_control_fd_table.ofds[slot->ofd_index];
    lpr_epoll_instance_t *instance = lpr_epoll_instance_for_object(object);
    if (instance == 0) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return object->active ? -LPR_LINUX_EINVAL : -LPR_LINUX_EBADF;
    }
    if (epoch) *epoch = (lpr_epoll_snapshot_epoch_t){
        .ofd_index = slot->ofd_index, .ofd_generation = slot->ofd_generation,
        .instance_generation = instance->generation,
    };
    for (uint32_t offset = 0; offset < instance->count; offset++) {
        const uint32_t i = (uint32_t)((instance->scan_cursor + offset) % instance->count);
        const lpr_epoll_interest_t *interest = &instance->interests[i];
        if ((interest->state & LPR_EPOLL_STATE_ONESHOT_DISABLED) != 0) {
            continue;
        }
        const int target_fd = lpr_epoll_resolve_target_fd_unlocked(interest);
        if (target_fd < 0) {
            continue;
        }
        const lpr_ofd_t *target =
            &lpr_control_fd_table.ofds[interest->target_ofd_index];
        lpr_epoll_snapshot_t *item = &snapshot[*out_count];
        item->fd = target_fd;
        item->kind = lpr_ofd_ops_id(target);
        item->local_poll = item->kind == LPR_FD_OPS_UNIX ?
            __atomic_load_n(&((struct lpr_unix_socket *)lpr_backend_state_from_ofd(target))->mapped,
                __ATOMIC_ACQUIRE) != 0 ||
            __atomic_load_n(&((struct lpr_unix_socket *)lpr_backend_state_from_ofd(target))->readiness, __ATOMIC_ACQUIRE) != NULL :
            (item->kind == LPR_FD_OPS_SOCKET &&
             ((lpr_socket_backend_t *)lpr_backend_state_from_ofd(target))->domain == 16 &&
             __atomic_load_n(&((lpr_socket_backend_t *)lpr_backend_state_from_ofd(target))->readiness_address, __ATOMIC_ACQUIRE)) ||
            item->kind == LPR_FD_OPS_INPUT || item->kind == LPR_FD_OPS_PIPE ||
            item->kind == LPR_FD_OPS_DRM ||
            (item->kind == LPR_FD_OPS_EVENT &&
             ((lpr_event_backend_t *)lpr_backend_state_from_ofd(target))->subtype !=
                LPR_EVENT_BACKEND_INOTIFY);
        item->interest_index = (uint16_t)i;
        item->instance_generation = instance->generation;
        item->target_ofd_index = interest->target_ofd_index;
        item->registered_fd = interest->target_fd;
        item->target_generation = interest->target_generation;
        item->events = interest->events;
        item->observed_state = interest->state;
        item->data = interest->data;
        item->unix_sequence = interest->unix_sequence;
        (*out_count)++;
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);
    return 0;
}

static uint32_t lpr_epoll_interest_observe(
    lpr_epoll_interest_t *interest,
    uint32_t current,
    int consume)
{
    if (interest == 0 ||
        (interest->state & LPR_EPOLL_STATE_ONESHOT_DISABLED) != 0)
    {
        return 0;
    }
    current &= (interest->events | LPR_EPOLLERR | LPR_EPOLLHUP) &
        LPR_EPOLL_READY_BITS;
    uint32_t report = current;
    if ((interest->events & LPR_EPOLLET) != 0) {
        const uint32_t previous =
            interest->state & LPR_EPOLL_STATE_READY_MASK;
        uint32_t pending =
            (interest->state & LPR_EPOLL_STATE_PENDING_MASK) >>
            LPR_EPOLL_STATE_PENDING_SHIFT;
        pending |= current & ~previous;
        interest->state =
            (interest->state & LPR_EPOLL_STATE_ONESHOT_DISABLED) |
            current |
            (pending << LPR_EPOLL_STATE_PENDING_SHIFT);
        report = pending;
        if (consume && report != 0) {
            interest->state &= ~LPR_EPOLL_STATE_PENDING_MASK;
        }
    }
    if (consume && report != 0 &&
        (interest->events & LPR_EPOLLONESHOT) != 0)
    {
        interest->state |= LPR_EPOLL_STATE_ONESHOT_DISABLED;
    }
    return report;
}

static int64_t lpr_epoll_apply_observation(
    uint32_t epfd,
    const lpr_epoll_snapshot_t *item,
    uint32_t current,
    int consume,
    uint32_t *out_report,
    const struct unix_poll_sequence *sequence)
{
    *out_report = 0;
    lpr_fd_table_lock(&lpr_control_fd_table);
    if (epfd >= lpr_control_fd_table.entry_count ||
        !lpr_control_fd_table.entries[epfd].active)
    {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EBADF;
    }
    const lpr_fd_entry_t *slot = &lpr_control_fd_table.entries[epfd];
    if (slot->ofd_index >= lpr_control_fd_table.ofd_count) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EBADF;
    }
    lpr_epoll_instance_t *instance = lpr_epoll_instance_for_object(
        &lpr_control_fd_table.ofds[slot->ofd_index]);
    if (instance == 0) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return -LPR_LINUX_EINVAL;
    }
    /* The query ran outside the table lock. Its temporary logical descriptor
     * may have been reassigned while a dup still keeps the watched OFD alive.
     * Discard that result; the next snapshot resolves a surviving alias. */
    if (item->fd < 0 || (uint32_t)item->fd >= lpr_control_fd_table.entry_count ||
        !lpr_control_fd_table.entries[item->fd].active ||
        lpr_control_fd_table.entries[item->fd].ofd_index != item->target_ofd_index ||
        lpr_control_fd_table.entries[item->fd].ofd_generation != item->target_generation) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return 0;
    }
    /* CTL/close invalidates this slot identity, including DEL+ADD of the same
     * open file description. Its control doorbell requests a fresh snapshot.
     * Unchanged sets avoid a second linear search for every observed fd. */
    if (instance->generation == item->instance_generation && item->interest_index < instance->count) {
        lpr_epoll_interest_t *interest = &instance->interests[item->interest_index];
        if (!lpr_epoll_interest_matches(
                interest,
                item->registered_fd,
                item->target_ofd_index,
                item->target_generation))
        {
            lpr_fd_table_unlock(&lpr_control_fd_table);
            return 0;
        }
        if (sequence && (interest->events & LPR_EPOLLET)) {
            /* A different process can drain/refill without this epoll ever
             * seeing the falling edge. Do not infer history from level alone. */
            interest->state &= ~unix_poll_sequence_changed(&interest->unix_sequence, sequence);
            interest->unix_sequence = *sequence;
        }
        *out_report = lpr_epoll_interest_observe(
            interest, current, consume);
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return 0;
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);
    return 0;
}

static int64_t lpr_epoll_scan_fd(
    uint32_t epfd,
    lpr_linux_epoll_event_t *events,
    uint32_t maxevents,
    int cached_sockets,
    int consume, unsigned *wait_not_ready __attribute__((unused)));

static int64_t lpr_epoll_scan(
    uint32_t epfd,
    const lpr_epoll_snapshot_t *snapshot,
    uint32_t count,
    lpr_linux_epoll_event_t *events,
    uint32_t maxevents,
    int cached_sockets,
    int consume, unsigned *wait_not_ready __attribute__((unused)))
{
    /* Probe one fair anchor, then batch local readiness. If anything is
     * ready, returning that subset must not wait for unrelated broker RPCs.
     * Every interest becomes the anchor in turn; slow sources cannot starve.
     * Without local readiness, inspect all remaining sources before sleeping.
     * No negative cache, timer, or permanent scan budget is involved. */
    uint32_t ready = 0;
    int64_t failure = 0;
    for (uint32_t step = 0; step < 3u * count; step++) {
        const uint32_t phase = step / count;
        const uint32_t i = step % count;
        if (phase == 0 && i != 0) continue;
        if (phase == 1 && (i == 0 || !snapshot[i].local_poll)) continue;
        if (phase == 2 && (i == 0 || snapshot[i].local_poll)) continue;
        if (ready && (ready >= maxevents || phase == 2)) break;
        uint32_t current = 0;
        struct unix_poll_sequence sequence = {0};
        if (snapshot[i].kind == LPR_FD_OPS_UNIX) {
            int64_t observed = lpr_unix_socket_poll_sequence(snapshot[i].fd,
                snapshot[i].events | LPR_EPOLLERR | LPR_EPOLLHUP, &sequence);
            if (observed < 0) { failure = observed; break; }
            current = (uint32_t)observed;
        } else if (snapshot[i].kind == LPR_FD_OPS_INPUT) {
            int64_t observed = lpr_input_poll_sequence(snapshot[i].fd,
                snapshot[i].events | LPR_EPOLLERR | LPR_EPOLLHUP, &sequence);
            if (observed < 0) { failure = observed; break; }
            current = (uint32_t)observed;
        } else if (snapshot[i].kind == LPR_FD_OPS_SOCKET &&
            lpr_socket_backend(snapshot[i].fd) && lpr_socket_backend(snapshot[i].fd)->domain == 16) {
            int64_t observed = lpr_socket_poll_sequence(snapshot[i].fd,
                snapshot[i].events | LPR_EPOLLERR | LPR_EPOLLHUP, &sequence);
            if (observed < 0) { failure = observed; break; }
            current = (uint32_t)observed;
        } else if (snapshot[i].kind == LPR_FD_OPS_EPOLL) {
            lpr_linux_epoll_event_t nested_event;
            const int64_t nested_ready = lpr_epoll_scan_fd(
                (uint32_t)snapshot[i].fd,
                &nested_event,
                1,
                cached_sockets,
                0, wait_not_ready);
            if (nested_ready < 0) {
                failure = nested_ready;
                break;
            }
            if (nested_ready > 0 && (snapshot[i].events & LPR_EPOLLIN) != 0) {
                current = LPR_EPOLLIN;
            }
        } else {
            int eventfd_observed = 0;
            if (snapshot[i].kind == LPR_FD_OPS_EVENT) {
                lpr_fd_pin_t pin;
                if (lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)snapshot[i].fd, &pin) != 0) {
                    failure = -LPR_LINUX_EBADF;
                    break;
                }
                const lpr_event_backend_t *event = pin.state;
                if (pin.ops_id == LPR_FD_OPS_EVENT && event &&
                    event->subtype == LPR_EVENT_BACKEND_EVENTFD) {
                    current = lpr_event_counter_poll_sequence(event, snapshot[i].events, &sequence);
                    eventfd_observed = 1;
                }
                lpr_fd_unpin(&pin);
            }
            if (!eventfd_observed) {
                lpr_linux_pollfd_t pollfd = {.fd=snapshot[i].fd,
                    .events=(int16_t)(snapshot[i].events | LPR_EPOLLERR | LPR_EPOLLHUP)};
                int64_t status = cached_sockets ?
                    lpr_linux_poll_cached((uintptr_t)&pollfd, 1, wait_not_ready) :
                    lpr_linux_poll_current((uintptr_t)&pollfd, 1, wait_not_ready);
                if (status < 0) { failure = status; break; }
                current = (uint16_t)pollfd.revents &
                    (snapshot[i].events | LPR_EPOLLERR | LPR_EPOLLHUP) &
                    LPR_EPOLL_READY_BITS;
            }
        }
        uint32_t report = 0;
        const int can_consume = consume && ready < maxevents;
        const int64_t observation = lpr_epoll_apply_observation(
            epfd, &snapshot[i], current, can_consume, &report,
            (snapshot[i].kind == LPR_FD_OPS_UNIX || snapshot[i].kind == LPR_FD_OPS_INPUT ||
             sequence.source) ? &sequence : NULL);
#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG
        if (__atomic_load_n(&lpr_glycin_diag_armed, __ATOMIC_ACQUIRE) != 0u &&
            __atomic_load_n(
                &lpr_glycin_diag_socket_fd, __ATOMIC_ACQUIRE) ==
                (uint32_t)snapshot[i].fd)
        {
            lpr_glycin_diag_event(
                "epoll.observe",
                epfd,
                current,
                report,
                observation);
            lpr_glycin_diag_event(
                "epoll.interest",
                snapshot[i].events,
                snapshot[i].data,
                consume,
                ready);
        }
#endif
        if (observation != 0) {
            failure = observation;
            break;
        }
        if (report == 0) {
            continue;
        }
        if (ready >= maxevents) {
            continue;
        }
        events[ready].events = report;
        events[ready].data = snapshot[i].data;
        ready++;
    }
    if (consume && ready && count) {
        lpr_fd_table_lock(&lpr_control_fd_table);
        if (epfd < lpr_control_fd_table.entry_count &&
            lpr_control_fd_table.entries[epfd].active) {
            const lpr_fd_entry_t *slot = &lpr_control_fd_table.entries[epfd];
            if (slot->ofd_index < lpr_control_fd_table.ofd_count) {
                lpr_epoll_instance_t *instance = lpr_epoll_instance_for_object(
                    &lpr_control_fd_table.ofds[slot->ofd_index]);
                if (instance && instance->generation == snapshot[0].instance_generation)
                    instance->scan_cursor = (uint64_t)snapshot[0].interest_index + 1;
            }
        }
        lpr_fd_table_unlock(&lpr_control_fd_table);
    }
    return ready ? (int64_t)ready : failure;
}

static int64_t lpr_epoll_scan_fd(
    uint32_t epfd,
    lpr_linux_epoll_event_t *events,
    uint32_t maxevents,
    int cached_sockets,
    int consume, unsigned *wait_not_ready __attribute__((unused)))
{
    lpr_epoll_snapshot_t snapshot[LPR_EPOLL_MAX_INTERESTS];
    uint32_t count = 0;
    const int64_t status = lpr_epoll_snapshot(epfd, snapshot, &count, NULL);
    if (status != 0) return status;
    return lpr_epoll_scan(
        epfd, snapshot, count, events, maxevents, cached_sockets, consume, wait_not_ready);
}

int64_t lpr_epoll_add_wait_graph(
    uint64_t root_epfd_raw,
    lpr_wait_graph_t *graph)
{
    if (root_epfd_raw > LPR_LINUX_FD_MAX || graph == 0)
        return root_epfd_raw > LPR_LINUX_FD_MAX ?
            -LPR_LINUX_EBADF : -LPR_LINUX_EFAULT;
    const uint32_t root_epfd = (uint32_t)root_epfd_raw;
    uint32_t queue[LPR_WAIT_GRAPH_MAX_LEAVES];
    uint64_t instances[LPR_WAIT_GRAPH_MAX_LEAVES];
    uint32_t queue_count = 0;
    uint32_t cursor = 0;
    lpr_epoll_backend_t *root = lpr_epoll_backend(root_epfd);
    if (root == 0) return -LPR_LINUX_EBADF;
    queue[queue_count] = root_epfd;
    instances[queue_count++] = root->instance;

    while (cursor < queue_count) {
        const uint32_t epfd = queue[cursor++];
        lpr_epoll_backend_t *backend = lpr_epoll_backend(epfd);
        if (backend == 0 || backend->wait_fd.raw < 16)
            return -LPR_LINUX_EBADF;
        int64_t status = lpr_wait_graph_add_control(
            graph, backend->wait_fd.raw);
        if (status != 0) return status;

        lpr_epoll_snapshot_t snapshot[LPR_EPOLL_MAX_INTERESTS];
        uint32_t count = 0;
        status = lpr_epoll_snapshot(epfd, snapshot, &count, NULL);
        if (status != 0) return status;
        for (uint32_t i = 0; i < count; ++i) {
            if (snapshot[i].kind == LPR_FD_OPS_UNIX) {
                const uint32_t state = snapshot[i].observed_state;
                const uint32_t ignore = snapshot[i].events & LPR_EPOLLET ?
                    (state & LPR_EPOLL_STATE_READY_MASK) &
                    ~((state & LPR_EPOLL_STATE_PENDING_MASK) >> LPR_EPOLL_STATE_PENDING_SHIFT) : 0;
                status = lpr_wait_graph_add_unix_sequence(graph, (uint32_t)snapshot[i].fd,
                    snapshot[i].events | LPR_EPOLLERR | LPR_EPOLLHUP, ignore,
                    &snapshot[i].unix_sequence);
                if (status != 0) return status;
                continue;
            }
            if (snapshot[i].kind == LPR_FD_OPS_INPUT) {
                uint32_t state = snapshot[i].observed_state;
                uint32_t ignore = snapshot[i].events & LPR_EPOLLET ?
                    (state & LPR_EPOLL_STATE_READY_MASK) &
                    ~((state & LPR_EPOLL_STATE_PENDING_MASK) >> LPR_EPOLL_STATE_PENDING_SHIFT) : 0;
                status = lpr_wait_graph_add_input(graph, snapshot[i].fd, snapshot[i].events, ignore,
                    &snapshot[i].unix_sequence);
                if (status) return status;
                continue;
            }
            if (snapshot[i].kind == LPR_FD_OPS_SOCKET &&
                lpr_socket_backend(snapshot[i].fd) && lpr_socket_backend(snapshot[i].fd)->domain == 16) {
                uint32_t state=snapshot[i].observed_state;
                uint32_t ignore=snapshot[i].events & LPR_EPOLLET ?
                    (state & LPR_EPOLL_STATE_READY_MASK) &
                    ~((state & LPR_EPOLL_STATE_PENDING_MASK)>>LPR_EPOLL_STATE_PENDING_SHIFT):0;
                status=lpr_wait_graph_add_netlink(graph,snapshot[i].fd,
                    snapshot[i].events|LPR_EPOLLERR|LPR_EPOLLHUP,ignore,&snapshot[i].unix_sequence);
                if(status) return status;
                continue;
            }
            if (snapshot[i].kind != LPR_FD_OPS_EPOLL) {
                status = lpr_wait_graph_add_fd(
                    graph,
                    (uint64_t)(uint32_t)snapshot[i].fd,
                    snapshot[i].events | LPR_EPOLLERR | LPR_EPOLLHUP);
                if (status != 0) return status;
                continue;
            }
            lpr_epoll_backend_t *nested = lpr_epoll_backend(
                (uint64_t)(uint32_t)snapshot[i].fd);
            if (nested == 0) return -LPR_LINUX_EBADF;
            int known = 0;
            for (uint32_t j = 0; j < queue_count; ++j) {
                if (instances[j] == nested->instance) {
                    known = 1;
                    break;
                }
            }
            if (known) continue;
            if (queue_count >= LPR_WAIT_GRAPH_MAX_LEAVES)
                return -LPR_LINUX_ENOSPC;
            queue[queue_count] = (uint32_t)snapshot[i].fd;
            instances[queue_count++] = nested->instance;
        }
    }
    return 0;
}

int64_t lpr_linux_epoll_wait(
    uint64_t epfd_raw,
    uint64_t events_raw,
    uint64_t maxevents_raw,
    uint64_t timeout_raw, unsigned *wait_not_ready __attribute__((unused)))
{
    if (epfd_raw > LPR_LINUX_FD_MAX) {
        return -LPR_LINUX_EBADF;
    }
    if (maxevents_raw == 0 || maxevents_raw > 0x7fffffffu ||
        maxevents_raw > UINT64_MAX / sizeof(lpr_linux_epoll_event_t) ||
        !lpr_epoll_user_range_plausible(
            events_raw,
            maxevents_raw * sizeof(lpr_linux_epoll_event_t)))
    {
        return maxevents_raw == 0 || maxevents_raw > 0x7fffffffu ?
            -LPR_LINUX_EINVAL : -LPR_LINUX_EFAULT;
    }
    const int64_t timeout = (int64_t)timeout_raw;
    if (timeout < -1) {
        return -LPR_LINUX_EINVAL;
    }

    lpr_fd_arrays_init();
    lpr_wait_deadline_t deadline;
    int64_t status = lpr_wait_deadline_init(&deadline, timeout);
    if (status != 0) return status;
    int cached_sockets = 1;
    for (;;) {
        lpr_epoll_snapshot_t snapshot[LPR_EPOLL_MAX_INTERESTS];
        uint32_t count = 0;
        lpr_epoll_snapshot_epoch_t epoch;
        const int64_t snapshot_status =
            lpr_epoll_snapshot((uint32_t)epfd_raw, snapshot, &count, &epoch);
        if (snapshot_status != 0) {
            return snapshot_status;
        }
        const int64_t ready = lpr_epoll_scan(
            (uint32_t)epfd_raw,
            snapshot,
            count,
            (lpr_linux_epoll_event_t *)(uintptr_t)events_raw,
            (uint32_t)maxevents_raw,
            cached_sockets,
            1, wait_not_ready);
#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG
        if (__atomic_load_n(&lpr_glycin_diag_armed, __ATOMIC_ACQUIRE) != 0u &&
            __atomic_load_n(
                &lpr_glycin_diag_socket_fd, __ATOMIC_ACQUIRE) != 0u &&
            ready != 0)
        {
            const lpr_linux_epoll_event_t *diag_events =
                (const lpr_linux_epoll_event_t *)(uintptr_t)events_raw;
            lpr_glycin_diag_event(
                "epoll.return",
                epfd_raw,
                ready > 0 ? diag_events[0].events : 0,
                ready > 0 ? diag_events[0].data : 0,
                ready);
            __atomic_store_n(
                &lpr_glycin_diag_follow_budget, 96u, __ATOMIC_RELEASE);
            lpr_glycin_diag_event("follow.arm", epfd_raw, ready, 96u, 0);
        }
#endif
        if (ready < 0 && lpr_epoll_wait_should_retry((uint32_t)epfd_raw, &epoch, ready))
            continue;
        if (ready != 0 || timeout == 0) {
            return ready;
        }

        int expired = 0;
        status = lpr_wait_deadline_expired(&deadline, &expired);
        if (status != 0) return status;
        if (expired) return 0;
        lpr_wait_graph_t graph;
        lpr_wait_graph_init(&graph);
        status = lpr_epoll_add_wait_graph(epfd_raw, &graph);
        if (status != 0) {
            if (lpr_epoll_wait_should_retry((uint32_t)epfd_raw, &epoch, status)) continue;
            return status;
        }
        status = lpr_wait_graph_block(&graph, &deadline, wait_not_ready);
        if (status != 0) {
            if (lpr_epoll_wait_should_retry((uint32_t)epfd_raw, &epoch, status)) continue;
            return status;
        }
        cached_sockets = 1;
    }
}

int64_t lpr_epoll_poll_events(uint64_t fd, uint32_t events, unsigned *wait_not_ready __attribute__((unused)))
{
    if (!lpr_linux_epoll_fd_active(fd))
        return -LPR_LINUX_EBADF;
    lpr_linux_epoll_event_t event;
    const int64_t ready = lpr_epoll_scan_fd(
        (uint32_t)fd,
        &event,
        1,
        1,
        0, wait_not_ready);
    if (ready < 0)
        return ready;
    return ready != 0 && (events & LPR_EPOLLIN) != 0 ? LPR_EPOLLIN : 0;
}

void lpr_epoll_note_fd_state(
    uint64_t fd_raw, uint32_t io_events, int64_t result, unsigned *wait_not_ready __attribute__((unused)))
{
    if (fd_raw > LPR_LINUX_FD_MAX) return;
    const uint32_t fd = (uint32_t)fd_raw;
    uint32_t target_ofd_index = UINT32_MAX;
    uint64_t target_generation = 0;
    uint32_t observed_events = 0;

    lpr_fd_table_lock(&lpr_control_fd_table);
    if (fd < lpr_control_fd_table.entry_count &&
        lpr_control_fd_table.entries[fd].active)
    {
        target_ofd_index = lpr_control_fd_table.entries[fd].ofd_index;
        if (target_ofd_index < lpr_control_fd_table.ofd_count) {
            lpr_ofd_t *target = &lpr_control_fd_table.ofds[target_ofd_index];
            target_generation = target->generation;
            for (uint32_t i = 0; i < lpr_control_fd_table.epoll_ofd_limit; ++i) {
                lpr_epoll_instance_t *instance = lpr_epoll_instance_for_object(
                    &lpr_control_fd_table.ofds[i]);
                if (instance == 0) continue;
                for (uint32_t j = 0; j < instance->count; ++j) {
                    lpr_epoll_interest_t *interest =
                        &instance->interests[j];
                    if (interest->target_ofd_index == target_ofd_index &&
                        interest->target_generation == target_generation &&
                        (interest->events & LPR_EPOLLET) != 0 &&
                        (interest->state &
                         LPR_EPOLL_STATE_ONESHOT_DISABLED) == 0)
                    {
                        /* EAGAIN observed this direction empty before the
                         * following poll. A peer can refill it in between;
                         * retain that falling edge so the refill is reported.
                         * Already pending events and other directions survive.
                         */
                        if (result == -LPR_LINUX_EAGAIN)
                            interest->state &= ~(io_events &
                                (LPR_EPOLLIN | LPR_EPOLLOUT));
                        observed_events |= interest->events |
                            LPR_EPOLLERR | LPR_EPOLLHUP;
                    }
                }
            }
        }
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);
    if (target_ofd_index == UINT32_MAX || observed_events == 0) return;

    lpr_linux_pollfd_t pollfd = {
        .fd = (int32_t)fd,
        .events = (int16_t)(observed_events & LPR_EPOLL_READY_BITS),
        .revents = 0,
    };
    if (lpr_linux_poll_current(
            (uint64_t)(uintptr_t)&pollfd, 1, wait_not_ready) < 0)
    {
        return;
    }
    const uint32_t current =
        (uint16_t)pollfd.revents & LPR_EPOLL_READY_BITS;
    pacha_fd_t notify_fds[LPR_WAIT_GRAPH_MAX_LEAVES];
    uint32_t notify_count = 0;

    lpr_fd_table_lock(&lpr_control_fd_table);
    if (fd >= lpr_control_fd_table.entry_count ||
        !lpr_control_fd_table.entries[fd].active ||
        lpr_control_fd_table.entries[fd].ofd_index != target_ofd_index ||
        target_ofd_index >= lpr_control_fd_table.ofd_count ||
        lpr_control_fd_table.ofds[target_ofd_index].generation !=
            target_generation)
    {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return;
    }
    for (uint32_t i = 0; i < lpr_control_fd_table.epoll_ofd_limit; ++i) {
        lpr_ofd_t *object = &lpr_control_fd_table.ofds[i];
        lpr_epoll_instance_t *instance =
            lpr_epoll_instance_for_object(object);
        if (instance == 0) continue;
        int became_pending = 0;
        for (uint32_t j = 0; j < instance->count; ++j) {
            lpr_epoll_interest_t *interest = &instance->interests[j];
            if (interest->target_ofd_index != target_ofd_index ||
                interest->target_generation != target_generation ||
                (interest->events & LPR_EPOLLET) == 0)
            {
                continue;
            }
            const uint32_t old_pending = interest->state &
                LPR_EPOLL_STATE_PENDING_MASK;
            (void)lpr_epoll_interest_observe(interest, current, 0);
            if (old_pending == 0 &&
                (interest->state & LPR_EPOLL_STATE_PENDING_MASK) != 0)
            {
                became_pending = 1;
            }
        }
        if (!became_pending || notify_count >= LPR_WAIT_GRAPH_MAX_LEAVES)
            continue;
        lpr_epoll_backend_t *backend =
            (lpr_epoll_backend_t *)lpr_backend_state_from_ofd(object);
        if (backend == 0 || backend->notify_fd.raw < 16) continue;
        int known = 0;
        for (uint32_t j = 0; j < notify_count; ++j) {
            if (notify_fds[j] == backend->notify_fd.raw) known = 1;
        }
        if (!known) notify_fds[notify_count++] = backend->notify_fd.raw;
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);
    for (uint32_t i = 0; i < notify_count; ++i) {
        lpr_epoll_notify_native(notify_fds[i]);
    }
}

int64_t lpr_linux_epoll_pwait(
    uint64_t epfd,
    uint64_t events,
    uint64_t maxevents,
    uint64_t timeout,
    uint64_t sigmask,
    uint64_t sigsetsize, unsigned *wait_not_ready __attribute__((unused)))
{
    uint64_t old_mask = 0;
    if (sigmask != 0) {
        if (sigsetsize != sizeof(uint64_t) ||
            !lpr_epoll_user_range_plausible(sigmask, sizeof(uint64_t)))
        {
            return sigsetsize != sizeof(uint64_t) ?
                -LPR_LINUX_EINVAL : -LPR_LINUX_EFAULT;
        }
        lpr_linux_wait_restore_mask = lpr_linux_signal_mask;
        lpr_linux_wait_restore_mask_active = 1;
        const int64_t mask_status = lpr_linux_rt_sigprocmask(
            LPR_LINUX_SIG_SETMASK,
            sigmask,
            (uint64_t)(uintptr_t)&old_mask,
            sizeof(old_mask));
        if (mask_status != 0) {
            lpr_linux_wait_restore_mask_active = 0;
            return mask_status;
        }
    }
    const int64_t result = lpr_linux_epoll_wait(epfd, events, maxevents, timeout, wait_not_ready);
    if (sigmask != 0) {
        /* Keep the temporary mask active until a native signal published
         * concurrently with an fd event has had a chance to claim the Linux
         * return frame.  Signal delivery abandons this dispatch stack; the
         * signal frame restores old_mask on rt_sigreturn. */
        lpr_linux_deliver_native_pending_frame_after_wait(
            result == LPR_WAIT_RESTART_SYSCALL ?
                -LPR_LINUX_EINTR : result, wait_not_ready);
        (void)lpr_linux_rt_sigprocmask(
            LPR_LINUX_SIG_SETMASK,
            (uint64_t)(uintptr_t)&old_mask,
            0,
            sizeof(old_mask));
        lpr_linux_wait_restore_mask_active = 0;
    }
    return result;
}

void lpr_epoll_before_close(uint64_t fd_raw)
{
    if (fd_raw > LPR_LINUX_FD_MAX) {
        return;
    }
    const uint32_t fd = (uint32_t)fd_raw;
    pacha_fd_t notify_fds[LPR_WAIT_GRAPH_MAX_LEAVES];
    uint32_t notify_count = 0;
    lpr_fd_table_lock(&lpr_control_fd_table);
    if (fd >= lpr_control_fd_table.entry_count || !lpr_control_fd_table.entries[fd].active) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return;
    }
    const lpr_fd_entry_t *slot = &lpr_control_fd_table.entries[fd];
    if (slot->ofd_index >= lpr_control_fd_table.ofd_count) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return;
    }
    lpr_ofd_t *closing = &lpr_control_fd_table.ofds[slot->ofd_index];
    if (!closing->active || closing->refcount == 0) {
        lpr_fd_table_unlock(&lpr_control_fd_table);
        return;
    }
    if (closing->refcount == 1) {
        for (uint32_t i = 0; i < lpr_control_fd_table.epoll_ofd_limit; i++) {
            lpr_ofd_t *object = &lpr_control_fd_table.ofds[i];
            lpr_epoll_instance_t *instance = lpr_epoll_instance_for_object(object);
            if (instance == 0) {
                continue;
            }
            for (uint32_t j = 0; j < instance->count;) {
                const lpr_epoll_interest_t *interest = &instance->interests[j];
                if (interest->target_ofd_index == slot->ofd_index &&
                    interest->target_generation == closing->generation)
                {
                    lpr_epoll_remove_interest(instance, j);
                    lpr_epoll_backend_t *backend =
                        (lpr_epoll_backend_t *)lpr_backend_state_from_ofd(object);
                    if (backend != 0 && backend->notify_fd.raw >= 16 &&
                        notify_count < LPR_WAIT_GRAPH_MAX_LEAVES)
                    {
                        int known = 0;
                        for (uint32_t k = 0; k < notify_count; ++k)
                            if (notify_fds[k] == backend->notify_fd.raw) known = 1;
                        if (!known) notify_fds[notify_count++] = backend->notify_fd.raw;
                    }
                    continue;
                }
                j++;
            }
        }
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);
    for (uint32_t i = 0; i < notify_count; ++i)
        lpr_epoll_notify_native(notify_fds[i]);
}
