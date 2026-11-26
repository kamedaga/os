#include "lpr_wait.h"

#include "lpr_filed_internal.h"
#include "lpr_gui_detail.h"
#include "lpr_unix/poll.h"

#define LPR_WAIT_NS_PER_MS 1000000ull
#define LPR_WAIT_NS_PER_SEC 1000000000ull
#define LPR_WAIT_FILED_RESCAN_NS LPR_WAIT_NS_PER_MS

enum {
    LPR_WAIT_DRAIN_NONE = 0u,
    LPR_WAIT_DRAIN_NATIVE = 1u,
    LPR_WAIT_DRAIN_EVENT = 2u,
};

static int64_t lpr_wait_now_ns(uint64_t *out_now)
{
    if (out_now == 0) return -LPR_LINUX_EFAULT;
    struct pachaos_timespec now;
    const int64_t status = lpr_pacha_clock_gettime(
        LPR_LINUX_CLOCK_MONOTONIC, &now);
    if (status != 0) return status;
    if (now.tv_sec > (UINT64_MAX - now.tv_nsec) / LPR_WAIT_NS_PER_SEC)
        return -LPR_LINUX_EOVERFLOW;
    *out_now = now.tv_sec * LPR_WAIT_NS_PER_SEC + now.tv_nsec;
    return 0;
}

void lpr_wait_graph_init(lpr_wait_graph_t *graph)
{
    if (graph == 0) return;
    /* Append operations initialize each entry before use. Only the active
     * prefixes are inspected or passed to a wait provider. */
    graph->native_not_ready = 0;
    graph->leaf_count = 0;
    graph->unix_count = 0;
    graph->netlink_count = 0;
    graph->immediate_ready = 0;
    graph->relative_deadline_ns = UINT64_MAX;
}

static int64_t lpr_wait_graph_add_leaf(
    lpr_wait_graph_t *graph,
    pacha_fd_t native_fd,
    uint64_t events,
    uint64_t min_write_bytes,
    uint8_t drain_mode,
    uint32_t logical_fd)
{
    if (graph == 0 || native_fd < 16) return -LPR_LINUX_EBADF;
    for (uint32_t i = 0; i < graph->leaf_count; ++i) {
        if (graph->leaves[i].fd != (uint64_t)native_fd) continue;
        graph->leaves[i].events |= events;
        if ((events & PACHA_FD_EVENT_WRITABLE) != 0 &&
            min_write_bytes > graph->leaves[i].min_write_bytes)
            graph->leaves[i].min_write_bytes = min_write_bytes;
        if (drain_mode > graph->drain_modes[i]) {
            graph->drain_modes[i] = drain_mode;
            graph->logical_fds[i] = logical_fd;
        }
        return 0;
    }
    if (graph->leaf_count >= LPR_WAIT_GRAPH_MAX_LEAVES)
        return -LPR_LINUX_ENOSPC;
    const uint32_t index = graph->leaf_count++;
    graph->leaves[index] = (struct pacha_pollfd){
        .fd = native_fd,
        .events = events,
        .min_write_bytes = (events & PACHA_FD_EVENT_WRITABLE) != 0 ?
            min_write_bytes : 0,
    };
    graph->drain_modes[index] = drain_mode;
    graph->logical_fds[index] = logical_fd;
    return 0;
}

int64_t lpr_wait_graph_add_native(
    lpr_wait_graph_t *graph,
    pacha_fd_t native_fd,
    uint64_t events)
{
    return lpr_wait_graph_add_leaf(
        graph, native_fd, events, 0, LPR_WAIT_DRAIN_NONE, UINT32_MAX);
}

int64_t lpr_wait_graph_add_native_min(
    lpr_wait_graph_t *graph,
    pacha_fd_t native_fd,
    uint64_t events,
    uint64_t min_write_bytes)
{
    return lpr_wait_graph_add_leaf(
        graph,
        native_fd,
        events,
        min_write_bytes,
        LPR_WAIT_DRAIN_NONE,
        UINT32_MAX);
}

int64_t lpr_wait_graph_add_control(
    lpr_wait_graph_t *graph,
    pacha_fd_t native_fd)
{
    return lpr_wait_graph_add_leaf(
        graph, native_fd, PACHA_FD_EVENT_READABLE,
        0, LPR_WAIT_DRAIN_NATIVE, UINT32_MAX);
}

static void lpr_wait_graph_add_relative_deadline(
    lpr_wait_graph_t *graph,
    uint64_t remaining_ns)
{
    if (remaining_ns < graph->relative_deadline_ns)
        graph->relative_deadline_ns = remaining_ns;
}

int64_t lpr_wait_graph_add_unix(lpr_wait_graph_t *graph, uint32_t fd,
    uint32_t events, uint32_t ignore_ready)
{
    return lpr_wait_graph_add_unix_sequence(graph, fd, events, ignore_ready, NULL);
}

int64_t lpr_wait_graph_add_unix_sequence(lpr_wait_graph_t *graph, uint32_t fd,
    uint32_t events, uint32_t ignore_ready, const struct unix_poll_sequence *sequence)
{
    if (!graph) return -LPR_LINUX_EFAULT;
    for (uint32_t i = 0; i < graph->unix_count; i++) {
        if (graph->unix_interests[i].fd != fd) continue;
        graph->unix_interests[i].events |= events;
        graph->unix_interests[i].ignore_ready &= ignore_ready;
        if (sequence) graph->unix_interests[i].ignore_ready &=
            ~unix_poll_sequence_changed(&graph->unix_interests[i].sequence, sequence);
        return 0;
    }
    if (graph->unix_count == LPR_WAIT_GRAPH_MAX_LEAVES) return -LPR_LINUX_ENOSPC;
    graph->unix_interests[graph->unix_count].fd = fd;
    graph->unix_interests[graph->unix_count].events = events;
    graph->unix_interests[graph->unix_count].ignore_ready = ignore_ready;
    graph->unix_interests[graph->unix_count++].sequence = sequence ? *sequence :
        (struct unix_poll_sequence){0};
    return 0;
}

int64_t lpr_wait_graph_add_netlink(lpr_wait_graph_t *graph, uint32_t fd,
    uint32_t events,uint32_t ignore,const struct unix_poll_sequence *sequence)
{
    for(unsigned i=0;i<graph->netlink_count;i++) {
        if(graph->netlink_interests[i].fd!=fd)continue;
        graph->netlink_interests[i].events|=events;
        graph->netlink_interests[i].ignore_ready&=ignore;
        if(sequence)graph->netlink_interests[i].ignore_ready &=
            ~unix_poll_sequence_changed(&graph->netlink_interests[i].sequence,sequence);
        return 0;
    }
    if (graph->netlink_count == LPR_WAIT_GRAPH_MAX_LEAVES) return -LPR_LINUX_ENOSPC;
    unsigned i=graph->netlink_count++;
    graph->netlink_interests[i].fd=fd;
    graph->netlink_interests[i].events=events;
    graph->netlink_interests[i].ignore_ready=ignore;
    graph->netlink_interests[i].sequence=sequence?*sequence:(struct unix_poll_sequence){0};
    return 0;
}

int64_t lpr_wait_graph_add_input(lpr_wait_graph_t *graph, uint64_t fd,
    uint32_t events, uint32_t ignore, const struct unix_poll_sequence *sequence)
{
    int ready = lpr_input_prepare_wait_sequence(fd, events, ignore, sequence);
    if (ready < 0) return ready;
    if (ready) graph->immediate_ready = 1;
    return lpr_wait_graph_add_leaf(graph, lpr_input_native_wait_fd(fd),
        PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP,
        0, LPR_WAIT_DRAIN_NONE, (uint32_t)fd);
}

int64_t lpr_wait_graph_add_fd(
    lpr_wait_graph_t *graph,
    uint64_t fd,
    uint32_t events)
{
    if (graph == 0) return -LPR_LINUX_EFAULT;
    if (lpr_cgroup_active(fd)) {
        lpr_wait_graph_add_relative_deadline(graph, LPR_WAIT_FILED_RESCAN_NS);
        return 0;
    }
    if (lpr_unix_socket_active(fd)) return lpr_wait_graph_add_unix(graph, (uint32_t)fd, events, 0);
    if (lpr_linux_pipe_fd_active(fd)) {
        const lpr_pipe_backend_t *pipe = lpr_pipe_backend(fd);
        return pipe != 0 ? lpr_wait_graph_add_native_min(
            graph,
            pipe->native.raw,
            lpr_pipe_poll_events_to_pacha(events | 0x0008u),
            (events & 0x0004u) != 0 ? LPR_LINUX_PIPE_BUF_BYTES : 0) :
            -LPR_LINUX_EBADF;
    }
    if (lpr_linux_tty_fd_active(fd)) {
        const lpr_tty_backend_t *tty = lpr_tty_backend(fd);
        return tty != 0 ? lpr_wait_graph_add_leaf(
            graph, tty->wait_fd.raw, PACHA_FD_EVENT_READABLE,
            0, LPR_WAIT_DRAIN_NATIVE, (uint32_t)fd) :
            -LPR_LINUX_EBADF;
    }
    if (lpr_linux_drm_fd_active(fd)) {
        return lpr_wait_graph_add_native(graph, lpr_drm_native_wait_fd(fd),
            PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP);
    }
    if (lpr_audio_backend(fd))
        return lpr_wait_graph_add_native(graph, lpr_audio_backend(fd)->native.raw,
            PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP);
    if (lpr_linux_input_fd_active(fd))
        return lpr_wait_graph_add_input(graph, fd, events, 0, 0);
    if (lpr_linux_sync_file_fd_active(fd))
        /* Error is reported even when POLLIN was not requested. Keep the
         * producer's loss wakeable so the rescan can return POLLERR. */
        return lpr_wait_graph_add_native(
            graph, lpr_sync_file_native_wait_fd(fd),
            PACHA_FD_EVENT_HANGUP |
                ((events & 0x0001u) ? PACHA_FD_EVENT_READABLE : 0));
    if (lpr_linux_epoll_fd_active(fd))
        return lpr_epoll_add_wait_graph(fd, graph);
    if (lpr_linux_socket_fd_active(fd)) {
        if (lpr_socket_backend(fd)->domain == 16)
            return lpr_wait_graph_add_netlink(graph,fd,events,0,NULL);
        const pacha_fd_t native_fd = lpr_linux_socket_native_wait_fd(fd);
#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG
        const lpr_socket_backend_t *socket = lpr_socket_backend(fd);
        if (socket != 0 &&
            (socket->reserved0 & LPR_SOCKET_DIAG_DBUS) != 0u)
        {
            lpr_glycin_diag_event(
                "wait.add.socket", fd, (uint64_t)native_fd,
                events, graph->leaf_count);
        }
#endif
        return lpr_wait_graph_add_leaf(
            graph, native_fd, PACHA_FD_EVENT_READABLE,
            0, LPR_WAIT_DRAIN_NATIVE, (uint32_t)fd);
    }
    if (lpr_linux_inotify_active(fd)) {
        if ((events & 0x0001u) == 0)
            return 0;
        return lpr_wait_graph_add_leaf(
            graph, lpr_eventfd_native_wait_fd(fd), PACHA_FD_EVENT_READABLE,
            /* The timer is consumed by the inotify scan after wakeup. */
            0, LPR_WAIT_DRAIN_NONE, (uint32_t)fd);
    }
    if (lpr_linux_timerfd_active(fd)) {
        if ((events & 0x0001u) == 0)
            return 0;
        uint64_t remaining_ns = UINT64_MAX;
        const int64_t status = lpr_timerfd_remaining_ns(fd, &remaining_ns);
        if (status != 0) return status;
        if (remaining_ns != UINT64_MAX)
            lpr_wait_graph_add_relative_deadline(graph, remaining_ns);
        return lpr_wait_graph_add_leaf(
            graph, lpr_eventfd_native_wait_fd(fd), PACHA_FD_EVENT_READABLE,
            0, LPR_WAIT_DRAIN_EVENT, (uint32_t)fd);
    }
    const lpr_event_backend_t *pidfd = lpr_event_backend(fd);
    if (pidfd && pidfd->subtype == LPR_EVENT_BACKEND_PIDFD)
        return lpr_wait_graph_add_leaf(graph, pidfd->wait_fd.raw, PACHA_FD_EVENT_HANGUP,
            0, LPR_WAIT_DRAIN_NONE, (uint32_t)fd);
    if (lpr_linux_signalfd_active(fd)) {
        if ((events & 0x0001u) == 0)
            return 0;
        return lpr_wait_graph_add_leaf(
            graph, lpr_eventfd_native_wait_fd(fd), PACHA_FD_EVENT_READABLE,
            0, LPR_WAIT_DRAIN_EVENT, (uint32_t)fd);
    }
    if (lpr_linux_eventfd_active(fd)) {
        const pacha_fd_t native_fd = lpr_eventfd_native_wait_fd(fd);
#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG
        if (__atomic_load_n(&lpr_glycin_diag_armed, __ATOMIC_ACQUIRE) != 0u) {
            const lpr_event_backend_t *event = lpr_event_backend(fd);
            lpr_glycin_diag_event(
                "event.wait.add", fd,
                event != 0 ? event->counter : 0,
                event != 0 ? event->notify_pending : 0,
                native_fd);
        }
#endif
        return lpr_wait_graph_add_leaf(
            graph, native_fd, PACHA_FD_EVENT_READABLE,
            0, LPR_WAIT_DRAIN_EVENT, (uint32_t)fd);
    }
    if (lpr_linux_filed_fd_active(fd)) {
        /* Filed retains the Linux open description but cannot export its
         * waitqueue as a native capability.  Keep native signals immediately
         * interruptible and bound the readiness rescan without spinning. */
        if (lpr_filed_poll_needs_rescan(fd))
            lpr_wait_graph_add_relative_deadline(
                graph, LPR_WAIT_FILED_RESCAN_NS);
        return 0;
    }
    if (lpr_linux_device_fd_active(fd))
        return 0;
    return -LPR_LINUX_EBADF;
}

int64_t lpr_wait_deadline_init(
    lpr_wait_deadline_t *deadline,
    int64_t timeout_ms)
{
    if (deadline == 0) return -LPR_LINUX_EFAULT;
    lpr_memset(deadline, 0, sizeof(*deadline));
    if (timeout_ms < 0) return 0;
    const uint64_t timeout_ns =
        (uint64_t)timeout_ms > UINT64_MAX / LPR_WAIT_NS_PER_MS ?
        UINT64_MAX : (uint64_t)timeout_ms * LPR_WAIT_NS_PER_MS;
    return lpr_wait_deadline_init_ns(deadline, timeout_ns);
}

int64_t lpr_wait_deadline_init_ns(
    lpr_wait_deadline_t *deadline,
    uint64_t timeout_ns)
{
    if (deadline == 0) return -LPR_LINUX_EFAULT;
    lpr_memset(deadline, 0, sizeof(*deadline));
    uint64_t now = 0;
    const int64_t status = lpr_wait_now_ns(&now);
    if (status != 0) return status;
    deadline->finite = 1;
    deadline->expires_ns = timeout_ns > UINT64_MAX - now ?
        UINT64_MAX : now + timeout_ns;
    return 0;
}

static int64_t lpr_wait_deadline_remaining(
    const lpr_wait_deadline_t *deadline,
    uint64_t *out_remaining)
{
    if (out_remaining == 0) return -LPR_LINUX_EFAULT;
    *out_remaining = UINT64_MAX;
    if (deadline == 0 || !deadline->finite) return 0;
    uint64_t now = 0;
    const int64_t status = lpr_wait_now_ns(&now);
    if (status != 0) return status;
    *out_remaining = deadline->expires_ns > now ?
        deadline->expires_ns - now : 0;
    return 0;
}

int64_t lpr_wait_deadline_expired(
    const lpr_wait_deadline_t *deadline,
    int *out_expired)
{
    if (out_expired == 0) return -LPR_LINUX_EFAULT;
    uint64_t remaining = UINT64_MAX;
    const int64_t status = lpr_wait_deadline_remaining(deadline, &remaining);
    if (status != 0) return status;
    *out_expired = remaining == 0;
    return 0;
}

static int64_t lpr_wait_sleep(uint64_t wait_ns)
{
    if (wait_ns == 0) return 0;
    const struct pachaos_timespec delay = {
        .tv_sec = wait_ns / LPR_WAIT_NS_PER_SEC,
        .tv_nsec = wait_ns % LPR_WAIT_NS_PER_SEC,
    };
    return lpr_pacha_nanosleep(&delay);
}

struct lpr_native_wait_cache {
    uint64_t process_token;
    uint32_t count, valid;
    struct { uint64_t fd, events, minimum; } items[LPR_WAIT_GRAPH_MAX_LEAVES];
};
#define LPR_NATIVE_WAIT_CACHE_BYTES ((sizeof(struct lpr_native_wait_cache) + 4095u) & ~4095ull)

void lpr_wait_thread_release(lpr_thread_record_t *record)
{
    if (!record || !record->native_wait_set) return;
    (void)lpr_pacha_syscall4(PACHA_FD_SYSCALL_WAIT_MANY, 0, 0, 0, PACHA_FD_WAIT_SET_CLEAR);
    (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP,
        (uint64_t)(uintptr_t)record->native_wait_set, LPR_NATIVE_WAIT_CACHE_BYTES);
    record->native_wait_set = NULL;
}

int64_t lpr_wait_native_retained_fds(struct pacha_pollfd *leaves,
    uint32_t count, uint64_t timeout, uint64_t native_flags)
{
    lpr_thread_record_t *record = NULL;
    const int found = lpr_thread_current_record(&record);
    if (found != 0 || record == NULL)
        return lpr_pacha_syscall4(PACHA_FD_SYSCALL_WAIT_MANY,
            (uint64_t)(uintptr_t)leaves, count, timeout, native_flags);
    struct lpr_native_wait_cache *cache = record->native_wait_set;
    if (!cache) {
        /* Do not enlarge clone's stack-resident thread record. A bounded
         * private mapping is created only for a thread that actually waits. */
        const int64_t mapped = lpr_pacha_syscall6(PACHAOS_SYSCALL_MMAP, 0, 0,
            LPR_NATIVE_WAIT_CACHE_BYTES, PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
            PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS, 0);
        if (mapped < 4096) return -LPR_LINUX_ENOMEM;
        cache = record->native_wait_set = (void *)(uintptr_t)mapped;
        lpr_memset(cache, 0, sizeof(*cache));
    }
    unsigned same = cache->valid && cache->process_token == lpr_supervisor_token &&
        cache->count == count;
    for (uint32_t i = 0; same && i < count; ++i)
        same = cache->items[i].fd == leaves[i].fd &&
            cache->items[i].events == leaves[i].events &&
            cache->items[i].minimum == leaves[i].min_write_bytes;
    uint64_t flags = native_flags | (same ? PACHA_FD_WAIT_SET_REUSE : PACHA_FD_WAIT_SET_REPLACE);
    int64_t result = lpr_pacha_syscall4(PACHA_FD_SYSCALL_WAIT_MANY,
        (uint64_t)(uintptr_t)leaves, count, timeout, flags);
    if (result == PACHA_FD_WAIT_SET_INVALIDATED && same) {
        same = 0;
        result = lpr_pacha_syscall4(PACHA_FD_SYSCALL_WAIT_MANY,
            (uint64_t)(uintptr_t)leaves, count, timeout,
            native_flags | PACHA_FD_WAIT_SET_REPLACE);
    }
    if (!same) {
        uint32_t ready = 0;
        for (uint32_t i = 0; i < count; ++i) ready += leaves[i].revents != 0;
        cache->valid = (result > 0 && result == ready) ||
            (result == PACHA_SYSCALL_ERR_NOT_READY && ready == 0);
        cache->process_token = lpr_supervisor_token;
        cache->count = count;
        for (uint32_t i = 0; i < count; ++i) {
            cache->items[i].fd = leaves[i].fd;
            cache->items[i].events = leaves[i].events;
            cache->items[i].minimum = leaves[i].min_write_bytes;
        }
    }
    return result;
}

static int64_t lpr_wait_graph_block_native(
    lpr_wait_graph_t *graph,
    const lpr_wait_deadline_t *deadline)
{
    if (graph == 0) return -LPR_LINUX_EFAULT;
#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG
    uint32_t diag_watch_index = UINT32_MAX;
    uint32_t diag_watch_fd = 0;
    for (uint32_t i = 0; i < graph->leaf_count; ++i) {
        const uint32_t logical_fd = graph->logical_fds[i];
        if (logical_fd == UINT32_MAX ||
            !lpr_linux_socket_fd_active(logical_fd))
            continue;
        const lpr_socket_backend_t *socket = lpr_socket_backend(logical_fd);
        if (socket != 0 &&
            (socket->reserved0 & LPR_SOCKET_DIAG_DBUS) != 0u)
        {
            diag_watch_fd = logical_fd;
            diag_watch_index = i;
            break;
        }
    }
#endif
    uint64_t wait_ns = UINT64_MAX;
    const int64_t deadline_status =
        lpr_wait_deadline_remaining(deadline, &wait_ns);
    if (deadline_status != 0) return deadline_status;
    if (graph->relative_deadline_ns < wait_ns)
        wait_ns = graph->relative_deadline_ns;
    if (wait_ns == 0) return 0;

    uint64_t wait_started_ns = 0;
    if (wait_ns != UINT64_MAX) {
        const int64_t now_status = lpr_wait_now_ns(&wait_started_ns);
        if (now_status != 0) return now_status;
    }

#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG
    if (diag_watch_index != UINT32_MAX) {
        lpr_glycin_diag_event(
            "wait.block.enter",
            diag_watch_fd,
            (uint64_t)(uint32_t)graph->leaves[diag_watch_index].fd,
            graph->leaf_count,
            wait_ns == UINT64_MAX ? -1 : (int64_t)wait_ns);
    }
#endif

    int64_t status = 0;
    if (graph->leaf_count == 0) {
        if (wait_ns != UINT64_MAX) {
            status = lpr_wait_sleep(wait_ns);
        } else {
            pacha_fd_t local_fd = -1;
            pacha_fd_t remote_fd = -1;
            status = lpr_native_wait_pair(&local_fd, &remote_fd);
            if (status == 0) {
                struct pacha_pollfd leaf = {
                    .fd = local_fd,
                    .events = PACHA_FD_EVENT_READABLE,
                };
                status = lpr_pacha_syscall4(
                    PACHA_FD_SYSCALL_WAIT_MANY,
                    (uint64_t)(uintptr_t)&leaf,
                    1,
                    PACHA_FD_WAIT_FOREVER,
                    0);
            }
            if (local_fd >= 16)
                (void)lpr_close_native_fd_if_open((uint64_t)(uint32_t)local_fd);
            if (remote_fd >= 16)
                (void)lpr_close_native_fd_if_open((uint64_t)(uint32_t)remote_fd);
        }
    } else {
        uint64_t timeout_ticks = PACHA_FD_WAIT_FOREVER;
        if (wait_ns != UINT64_MAX) {
            timeout_ticks = wait_ns / LPR_WAIT_NS_PER_MS;
            if (wait_ns % LPR_WAIT_NS_PER_MS != 0) timeout_ticks++;
            if (timeout_ticks == PACHA_FD_WAIT_FOREVER) timeout_ticks--;
        }
#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG && \
    defined(LPR_WAIT_ENTRY_DIAG) && LPR_WAIT_ENTRY_DIAG
        lpr_wait_native_diag_event(
            "native.enter",
            (uint64_t)(uint32_t)graph->leaves[0].fd,
            graph->leaves[0].events,
            graph->leaf_count,
            timeout_ticks,
            0);
#endif
#if defined(LPR_GUI_PROFILE) && LPR_GUI_PROFILE
        const int gui = lpr_gui_profile_current_thread();
        const uint64_t gui_start = gui ? pacha_trace_read_tsc() : 0;
#endif
        status = lpr_wait_native_retained_fds(graph->leaves, graph->leaf_count,
            timeout_ticks, 0);
#if defined(LPR_GUI_PROFILE) && LPR_GUI_PROFILE
        if (gui) {
            const uint64_t end = pacha_trace_read_tsc();
            uint64_t fd = UINT32_MAX, events = 0, ready = 0;
            if (status >= 0) {
                for (uint32_t i = 0; i < graph->leaf_count; ++i) {
                    if (graph->leaves[i].revents == 0) continue;
                    if (ready++ == 0) {
                        fd = graph->logical_fds[i];
                        events = graph->leaves[i].revents;
                    }
                }
            }
            lpr_gui_profile_span(LPR_GUI_WAIT_NATIVE, gui_start, end);
            const uint64_t handle = ready == 1 && fd != UINT32_MAX &&
                lpr_linux_socket_fd_active(fd) ? lpr_socket_backend(fd)->handle : 0;
            uint64_t type = 0;
            if (ready == 1 && fd != UINT32_MAX) {
                if (lpr_linux_socket_fd_active(fd)) type = 1;
                else if (lpr_linux_pipe_fd_active(fd)) type = 2;
                else if (lpr_linux_tty_fd_active(fd)) type = 3;
                else if (lpr_linux_eventfd_active(fd)) type = 4;
                else if (lpr_linux_timerfd_active(fd)) type = 5;
                else if (lpr_linux_inotify_active(fd)) type = 6;
                else if (lpr_linux_signalfd_active(fd)) type = 7;
                else if (lpr_linux_drm_fd_active(fd)) type = 8;
                else if (lpr_linux_input_fd_active(fd)) type = 9;
                else if (lpr_linux_sync_file_fd_active(fd)) type = 10;
                else if (lpr_linux_epoll_fd_active(fd)) type = 11;
            }
            lpr_gui_profile_wait(gui_start, end, fd, events,
                graph->leaf_count, ready, timeout_ticks, status, handle, type);
        }
#endif
#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG && \
    defined(LPR_WAIT_ENTRY_DIAG) && LPR_WAIT_ENTRY_DIAG
        lpr_wait_native_diag_event(
            "native.exit",
            (uint64_t)(uint32_t)graph->leaves[0].fd,
            graph->leaves[0].events,
            graph->leaf_count,
            timeout_ticks,
            status);
        if (status >= 0) {
            for (uint32_t i = 0; i < graph->leaf_count; ++i) {
                if (graph->leaves[i].revents == 0) continue;
                lpr_wait_native_diag_event(
                    "native.ready",
                    (uint64_t)(uint32_t)graph->leaves[i].fd,
                    graph->leaves[i].revents,
                    graph->logical_fds[i],
                    i,
                    0);
            }
        }
#endif
    }

#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG
    if (diag_watch_index != UINT32_MAX) {
        const uint64_t diag_revents =
            graph->leaves[diag_watch_index].revents;
        if (diag_revents != 0 || status < 0) {
            lpr_glycin_diag_event(
                "wait.block.exit",
                diag_watch_fd,
                graph->leaves[diag_watch_index].events,
                diag_revents,
                status);
        }
    }
#endif

#if defined(LPR_GUI_PROFILE) && LPR_GUI_PROFILE
    const int gui_drain = lpr_gui_profile_current_thread();
    const uint64_t gui_drain_start = gui_drain ? pacha_trace_read_tsc() : 0;
#endif
    if (status >= 0) {
        for (uint32_t i = 0; i < graph->leaf_count; ++i) {
            if ((graph->leaves[i].revents &
                 (PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP)) == 0)
                continue;
            if ((graph->leaves[i].revents & PACHA_FD_EVENT_HANGUP) &&
                graph->logical_fds[i] != UINT32_MAX &&
                lpr_linux_input_fd_active(graph->logical_fds[i]))
                lpr_input_mark_hangup(graph->logical_fds[i]);
            if (graph->drain_modes[i] == LPR_WAIT_DRAIN_EVENT)
                lpr_eventfd_drain_wait(graph->logical_fds[i]);
            else if (graph->drain_modes[i] == LPR_WAIT_DRAIN_NATIVE) {
                if (graph->logical_fds[i] != UINT32_MAX &&
                    lpr_linux_socket_fd_active(graph->logical_fds[i])) {
                    lpr_native_wait_drain(graph->leaves[i].fd);
                    lpr_linux_socket_mark_readable(graph->logical_fds[i]);
                } else {
                    lpr_native_wait_drain(graph->leaves[i].fd);
                }
            }
        }
    }
#if defined(LPR_GUI_PROFILE) && LPR_GUI_PROFILE
    if (gui_drain) lpr_gui_profile_span(
        LPR_GUI_WAIT_DRAIN, gui_drain_start, pacha_trace_read_tsc());
#endif

#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG
    if (diag_watch_index != UINT32_MAX) {
        const uint64_t diag_revents =
            graph->leaves[diag_watch_index].revents;
        if (diag_revents != 0 || status < 0) {
            lpr_glycin_diag_event(
                "wait.block.drained",
                diag_watch_fd,
                graph->leaves[diag_watch_index].events,
                diag_revents,
                status);
        }
    }
#endif

    /* termd forwards queued TTY signals through lpr_supervisor, whose native
     * process signal interrupts this wait.  Polling TERMD_OP_SIGNAL_TAKE here
     * would serialize every unrelated fd wake behind a second service RPC.
     * TTY operations still pump explicitly when their own reply reports
     * EINTR, closing the reply-versus-forwarding race at that boundary. */

    /* Native NOT_READY (2) shares its value with a successful two-leaf
     * completion. The poll wrapper clears outputs before entry; the kernel
     * writes two revents only for that successful completion. Treating it as
     * an interruption drains the socket token then restarts select with its
     * output fd_sets, losing every requested descriptor. A real interrupted
     * wait has no complete two-leaf output and retains the signal path. */
    uint32_t ready_count = 0;
    for (uint32_t i = 0; i < graph->leaf_count; ++i)
        ready_count += graph->leaves[i].revents != 0;
    const int retryable_wake =
        (status == PACHA_SYSCALL_ERR_NOT_READY && ready_count != 2) ||
         status == -PACHA_SYSCALL_ERR_NOT_READY ||
         status == -LPR_LINUX_EAGAIN;
    if (retryable_wake) {
        graph->native_not_ready = 1;
        int timed_out = 0;
        if (wait_ns != UINT64_MAX) {
            uint64_t now_ns = 0;
            const int64_t now_status = lpr_wait_now_ns(&now_ns);
            if (now_status != 0) return now_status;
            timed_out = now_ns >= wait_started_ns &&
                now_ns - wait_started_ns >= wait_ns;
        }
        return timed_out ? 0 : LPR_WAIT_RESTART_SYSCALL;
    }
    if (status >= 0)
        return 0;
    const int64_t linux_status = lpr_pacha_status_to_errno(status);
    return linux_status == -LPR_LINUX_EAGAIN ? 0 : linux_status;
}

static int64_t lpr_wait_graph_block_services(lpr_wait_graph_t *graph,const lpr_wait_deadline_t *deadline)
{
    return graph->unix_count ? lpr_unix_poll_block(graph,deadline,lpr_wait_graph_block_native) :
        lpr_wait_graph_block_native(graph,deadline);
}

int64_t lpr_wait_graph_block(lpr_wait_graph_t *graph, const lpr_wait_deadline_t *deadline, unsigned *wait_not_ready __attribute__((unused)))
{
    if (!graph) return -LPR_LINUX_EFAULT;
    graph->native_not_ready = 0;
    if (graph->immediate_ready) return 0;
    const int64_t result = graph->netlink_count ?
        lpr_netlink_poll_block(graph,deadline,lpr_wait_graph_block_services) :
        lpr_wait_graph_block_services(graph,deadline);
    if (wait_not_ready) *wait_not_ready |= graph->native_not_ready;
    return result;
}
