#include "../support/emfile_diag.h"
#include "../lpr_filed_internal.h"
#include "../lpr_isolation.h"
#include "../support/browser_diag.h"
#include "../lpr_fd/device.h"
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
#include "../lpr_common/boot_diagnostic.h"
#endif

enum { LPR_EXEC_BACKEND_SNAPSHOT_BYTES = 256u, LPR_EXEC_BACKEND_NATIVE_FDS = 3u };

int64_t lpr_linux_wait_process_fd(uint64_t process_fd, uint64_t *out_exit_code, unsigned *wait_not_ready __attribute__((unused)))
{
    if (process_fd < 16) {
        return -LPR_LINUX_ECHILD;
    }
    lpr_trace_process_event("wait_begin", process_fd, 0, 0);
    lpr_pacha_process_status_t st;
    for (;;) {
        lpr_memset(&st, 0, sizeof(st));
        const int64_t wait_status = lpr_pacha_syscall2(
            PACHA_PROCESS_SYSCALL_WAIT,
            process_fd,
            (uint64_t)(uintptr_t)&st);
        if (wait_status == 0) {
            if (out_exit_code != 0) {
                *out_exit_code = st.exit_code & 0xffu;
            }
            lpr_trace_process_event("wait_end", process_fd, st.exit_code & 0xffu, 0);
            return 0;
        }
        const int64_t errno_status = lpr_pacha_status_to_errno(wait_status);
        if (errno_status != -LPR_LINUX_EAGAIN) {
            lpr_trace_process_event("wait_error", process_fd, 0, errno_status);
            return errno_status;
        }
        lpr_wait_graph_t graph;
        lpr_wait_deadline_t deadline;
        lpr_wait_graph_init(&graph);
        int64_t fd_wait_status = lpr_wait_graph_add_native(
            &graph, (pacha_fd_t)process_fd, PACHA_FD_EVENT_READABLE);
        if (fd_wait_status == 0)
            fd_wait_status = lpr_wait_deadline_init(&deadline, -1);
        if (fd_wait_status == 0)
            fd_wait_status = lpr_wait_graph_block(&graph, &deadline, wait_not_ready);
        if (fd_wait_status != 0) {
            lpr_trace_process_event("wait_error", process_fd, 0, fd_wait_status);
            return fd_wait_status;
        }
    }
}

int64_t lpr_linux_try_wait_process_fd(uint64_t process_fd, uint64_t *out_exit_code)
{
    if (process_fd < 16) {
        return -LPR_LINUX_ECHILD;
    }
    lpr_pacha_process_status_t st;
    lpr_memset(&st, 0, sizeof(st));
    const int64_t wait_status = lpr_pacha_syscall2(
        PACHA_PROCESS_SYSCALL_WAIT,
        process_fd,
        (uint64_t)(uintptr_t)&st);
    if (wait_status == 0) {
        if (out_exit_code != 0) {
            *out_exit_code = st.exit_code & 0xffu;
        }
        return 0;
    }
    return lpr_pacha_status_to_errno(wait_status);
}

typedef struct lpr_exec_values_allocation {
    uint64_t mapping_bytes;
} lpr_exec_values_allocation_t;

static int exec_measure_vector(uint64_t raw, uint64_t budget,
    uint64_t *count, uint64_t *bytes)
{
    *count = 0;
    *bytes = 0;
    if (!raw) return 0;
    const char *const *vector = (const char *const *)(uintptr_t)raw;
    while (vector[*count]) {
        if (*count >= budget / sizeof(uint64_t)) return -LPR_LINUX_E2BIG;
#if LPR_ISOLATION_ENABLED
        /* ISOLATION.md "Guest pointers": the vector itself is checked at
         * dispatch and stays below the guard; each string must too. */
        if (!lpr_guest_range_ok((uint64_t)(uintptr_t)vector[*count], 1))
            return -LPR_LINUX_EFAULT;
#endif
        const size_t length = lpr_strnlen(vector[*count], 32u * 4096u);
        if (length == 32u * 4096u || length + 1u > budget - *bytes)
            return -LPR_LINUX_E2BIG;
        *bytes += length + 1u;
        ++*count;
    }
    return 0;
}

void lpr_exec_values_destroy(filed_exec_path_t *exec)
{
    if (exec && exec->allocation) {
        const lpr_exec_values_allocation_t *owned = exec->allocation;
        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP,
            (uint64_t)(uintptr_t)owned, owned->mapping_bytes);
        lpr_memset(exec, 0, sizeof(*exec));
    }
}

int lpr_exec_values_prepare(filed_exec_path_t *exec, const char *path,
    uint64_t argv_raw, uint64_t envp_raw, uint64_t variant_raw)
{
    if (!exec || !path) return -LPR_LINUX_EFAULT;
    const size_t path_bytes = lpr_strnlen(path, LPR_LINUX_PATH_MAX) + 1u;
    if (path_bytes > LPR_LINUX_PATH_MAX) return -LPR_LINUX_ENAMETOOLONG;
    char variant[FILED_EXEC_LPR_VARIANT_MAX_BYTES];
    size_t variant_bytes = 0;
    if (variant_raw) {
        /* Use the snapshot for both validation and serialization. A guest
         * thread can change its original buffer after any load. */
        size_t length = 0;
        for (; length < sizeof(variant); ++length) {
            const uint64_t address = variant_raw + length;
            if (!lpr_user_range_plausible(address, 1)) return -LPR_LINUX_EFAULT;
            variant[length] = *(const char *)(uintptr_t)address;
            if (!variant[length]) break;
        }
        if (!filed_exec_lpr_variant_valid(variant, length)) return -LPR_LINUX_EINVAL;
        variant_bytes = length + 1u;
    }
    /* Linux's argument allowance is derived from RLIMIT_STACK, bounded by
     * three quarters of _STK_LIM, and never below the historical ARG_MAX. */
    const uint64_t stack = lpr_linux_rlimits_initialized ?
        lpr_linux_rlimits[LPR_LINUX_RLIMIT_STACK].cur : 8ull * 1024ull * 1024ull;
    uint64_t budget = stack / 4u;
    if (budget > 6ull * 1024ull * 1024ull) budget = 6ull * 1024ull * 1024ull;
    if (budget < 32ull * 4096ull) budget = 32ull * 4096ull;
    uint64_t argc, envc, args_bytes, env_bytes;
    int status = exec_measure_vector(argv_raw, budget, &argc, &args_bytes);
    if (!status) status = exec_measure_vector(envp_raw, budget, &envc, &env_bytes);
    if (status) return status;
    if (!argc) { argc = 1; args_bytes = path_bytes; }
    if (argc > budget / 8 || envc > budget / 8 ||
        (argc + envc) > budget / 8 || args_bytes > budget - env_bytes ||
        args_bytes + env_bytes > budget - (argc + envc) * 8)
        return -LPR_LINUX_E2BIG;
    const uint64_t string_bytes = args_bytes + env_bytes;
    const uint64_t bytes = sizeof(lpr_exec_values_allocation_t) +
        (argc + envc) * sizeof(filed_exec_string_ref_t) + string_bytes + path_bytes +
        variant_bytes;
    const uint64_t mapped_bytes = lpr_page_align_up(bytes);
    const int64_t mapped = lpr_pacha_syscall6(PACHAOS_SYSCALL_MMAP, 0, 0,
        mapped_bytes, PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
        PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS, 0);
    if (mapped < 4096) return (int)lpr_pacha_status_to_errno(mapped);
    lpr_exec_values_allocation_t *owned = (void *)(uintptr_t)mapped;
    owned->mapping_bytes = mapped_bytes;
    exec->allocation = owned;
    exec->argc = argc;
    exec->envc = envc;
    exec->argv = (void *)(owned + 1);
    exec->envp = exec->argv + argc;
    exec->strings = (void *)(exec->envp + envc);
    exec->path = exec->strings + string_bytes + variant_bytes;
    lpr_memcpy(exec->path, path, path_bytes);
    for (unsigned list = 0; list < 2; ++list) {
        const char *const *source = (const void *)(uintptr_t)(list ? envp_raw : argv_raw);
        const uint64_t count = list ? envc : argc;
        filed_exec_string_ref_t *refs = list ? exec->envp : exec->argv;
        for (uint64_t i = 0; i < count; ++i) {
            const char *value = !list && (!source || !source[0]) ? exec->path : source[i];
            if (!value) { status = -LPR_LINUX_EFAULT; goto fail; }
#if LPR_ISOLATION_ENABLED
            /* Read again: check the value this copy uses. */
            if (value != exec->path && !lpr_guest_range_ok((uint64_t)(uintptr_t)value, 1)) {
                status = -LPR_LINUX_EFAULT; goto fail;
            }
#endif
            const size_t length = lpr_strnlen(value, 32u * 4096u) + 1u;
            if (length > 32u * 4096u || length > string_bytes - exec->string_bytes) {
                status = -LPR_LINUX_E2BIG; goto fail;
            }
            refs[i] = (filed_exec_string_ref_t){exec->string_bytes, length};
            lpr_memcpy(exec->strings + exec->string_bytes, value, length);
            exec->string_bytes += length;
        }
    }
    if (variant_bytes) {
        exec->lpr_variant = (filed_exec_string_ref_t){exec->string_bytes, variant_bytes};
        lpr_memcpy(exec->strings + exec->string_bytes, variant, variant_bytes);
        exec->string_bytes += variant_bytes;
    }
    return 0;
fail:
    lpr_exec_values_destroy(exec);
    return status;
}

uint64_t lpr_align_up_4096(uint64_t value)
{
    const uint64_t mask = 4096ull - 1ull;
    if (value > UINT64_MAX - mask) {
        return 0;
    }
    return (value + mask) & ~mask;
}

int lpr_exec_local_fd_active(uint64_t fd)
{
    return lpr_fd_is_filed(fd) ||
        lpr_linux_tty_fd_active(fd) ||
        lpr_linux_drm_fd_active(fd) ||
        lpr_linux_input_fd_active(fd) ||
        lpr_audio_backend(fd) != 0 ||
        lpr_linux_dmabuf_fd_active(fd) ||
        lpr_linux_sync_file_fd_active(fd) ||
        lpr_pipe_fd_is_active(fd) ||
        lpr_linux_inotify_active(fd) ||
        lpr_linux_eventfd_active(fd) ||
        lpr_linux_socket_fd_active(fd) ||
        lpr_linux_epoll_fd_active(fd);
}

static int lpr_exec_local_fd_preserve_unlocked(uint64_t fd)
{
    if (fd >= lpr_control_fd_table.entry_count) {
        return 0;
    }
    const lpr_fd_entry_t *slot = &lpr_control_fd_table.entries[fd];
    if (slot->active != 1 || slot->ofd_index >= lpr_control_fd_table.ofd_count) {
        return 0;
    }
    const lpr_ofd_t *file = &lpr_control_fd_table.ofds[slot->ofd_index];
    if (lpr_ofd_ops_id(file) == LPR_FD_OPS_EPOLL) {
        return 0;
    }
    return file->active &&
        lpr_ofd_ops_id(file) != LPR_FD_OPS_NONE &&
        (slot->fd_flags & LPR_FD_ENTRY_CLOEXEC) == 0;
}

static int lpr_fork_local_fd_preserve_unlocked(uint64_t fd)
{
    if (fd >= lpr_control_fd_table.entry_count) return 0;
    const lpr_fd_entry_t *entry = &lpr_control_fd_table.entries[fd];
    if (entry->active != 1 || entry->ofd_index >= lpr_control_fd_table.ofd_count)
        return 0;
    const lpr_ofd_t *ofd = &lpr_control_fd_table.ofds[entry->ofd_index];
    return ofd->active && lpr_ofd_ops_id(ofd) != LPR_FD_OPS_NONE;
}

int lpr_exec_local_fd_preserve(uint64_t fd, int *out_preserve)
{
    if (out_preserve == 0) {
        return -LPR_LINUX_EFAULT;
    }
    *out_preserve = 0;
    lpr_fd_arrays_init();
    lpr_fd_table_lock(&lpr_control_fd_table);
    *out_preserve = lpr_exec_local_fd_preserve_unlocked(fd);
    lpr_fd_table_unlock(&lpr_control_fd_table);
    return 0;
}

int lpr_count_exec_local_fds(uint64_t *out_count)
{
    if (out_count == 0) {
        return -LPR_LINUX_EFAULT;
    }
    lpr_fd_arrays_init();
    lpr_fd_table_lock(&lpr_control_fd_table);
    uint64_t count = 0;
    for (uint64_t fd = 0; fd < lpr_fd_table_capacity; fd += 1) {
        if (lpr_exec_local_fd_preserve_unlocked(fd)) {
            count++;
        }
    }
    *out_count = count;
    lpr_fd_table_unlock(&lpr_control_fd_table);
    return 0;
}

static uint64_t lpr_exec_backend_record_bytes(uint8_t ops_id)
{
    switch (ops_id) {
    case LPR_FD_OPS_FILED: return sizeof(lpr_filed_backend_t);
    case LPR_FD_OPS_CGROUP: return sizeof(lpr_cgroup_backend_t);
    case LPR_FD_OPS_DEVICE: return sizeof(lpr_device_backend_t);
    case LPR_FD_OPS_INSTALL_DISK: return sizeof(lpr_block_backend_t);
    case LPR_FD_OPS_TTY: return sizeof(lpr_tty_backend_t);
    case LPR_FD_OPS_DRM: return sizeof(lpr_drm_backend_t);
    case LPR_FD_OPS_INPUT: return sizeof(lpr_input_backend_t);
    case LPR_FD_OPS_AUDIO: return sizeof(lpr_audio_backend_t);
    case LPR_FD_OPS_PIPE: return sizeof(lpr_pipe_backend_t);
    case LPR_FD_OPS_EVENT: return sizeof(lpr_event_backend_t);
    case LPR_FD_OPS_SOCKET: return sizeof(lpr_socket_backend_t);
    case LPR_FD_OPS_UNIX: return sizeof(struct lpr_unix_socket);
    case LPR_FD_OPS_EPOLL: return sizeof(lpr_epoll_backend_t);
    case LPR_FD_OPS_DMABUF: return sizeof(lpr_dmabuf_backend_t);
    case LPR_FD_OPS_SYNC_FILE: return sizeof(lpr_sync_file_backend_t);
    default: return 0;
    }
}

static int lpr_transaction_track_lease(
    lpr_exec_transaction_t *transaction,
    uint32_t pin_index,
    pacha_fd_t fd);

static uint32_t lpr_exec_backend_native_fds(
    uint8_t ops_id,
    const void *state,
    pacha_fd_t out_fds[LPR_EXEC_BACKEND_NATIVE_FDS])
{
    if (out_fds == 0) return 0;
    for (unsigned i = 0; i < LPR_EXEC_BACKEND_NATIVE_FDS; ++i) out_fds[i] = -1;
    if (state == 0) return 0;
    uint32_t count = 0;
#define LPR_EXEC_ADD_NATIVE(value) do { \
    const pacha_fd_t native_fd__ = (value); \
    if (native_fd__ >= 16 && count < LPR_EXEC_BACKEND_NATIVE_FDS) out_fds[count++] = native_fd__; \
} while (0)
    switch (ops_id) {
    case LPR_FD_OPS_CGROUP:
        LPR_EXEC_ADD_NATIVE(((const lpr_cgroup_backend_t *)state)->description_fd.raw);
        break;
    case LPR_FD_OPS_FILED:
        LPR_EXEC_ADD_NATIVE(((const lpr_filed_backend_t *)state)->lease_fd.raw);
        break;
    case LPR_FD_OPS_DEVICE:
        LPR_EXEC_ADD_NATIVE(((const lpr_device_backend_t *)state)->description_fd.raw);
        break;
    case LPR_FD_OPS_UNIX:
        LPR_EXEC_ADD_NATIVE(((const struct lpr_unix_socket *)state)->handoff_fd);
        break;
    case LPR_FD_OPS_TTY:
        LPR_EXEC_ADD_NATIVE(((const lpr_tty_backend_t *)state)->wait_fd.raw);
        LPR_EXEC_ADD_NATIVE(((const lpr_tty_backend_t *)state)->lease_fd.raw);
        if (((const lpr_tty_backend_t *)state)->metadata.active)
            LPR_EXEC_ADD_NATIVE(((const lpr_tty_backend_t *)state)->metadata.lease_fd.raw);
        break;
    case LPR_FD_OPS_DRM:
        LPR_EXEC_ADD_NATIVE(((const lpr_drm_backend_t *)state)->wait_fd.raw);
        LPR_EXEC_ADD_NATIVE(((const lpr_drm_backend_t *)state)->lease_fd.raw);
        break;
    case LPR_FD_OPS_INPUT:
        LPR_EXEC_ADD_NATIVE(((const lpr_input_backend_t *)state)->wait_fd.raw);
        LPR_EXEC_ADD_NATIVE(((const lpr_input_backend_t *)state)->lease_fd.raw);
        LPR_EXEC_ADD_NATIVE(((const lpr_input_backend_t *)state)->ring_fd.raw);
        break;
    case LPR_FD_OPS_AUDIO:
        LPR_EXEC_ADD_NATIVE(((const lpr_audio_backend_t *)state)->native.raw);
        break;
    case LPR_FD_OPS_PIPE:
        LPR_EXEC_ADD_NATIVE(((const lpr_pipe_backend_t *)state)->native.raw);
        break;
    case LPR_FD_OPS_EVENT:
        LPR_EXEC_ADD_NATIVE(((const lpr_event_backend_t *)state)->wait_fd.raw);
        LPR_EXEC_ADD_NATIVE(((const lpr_event_backend_t *)state)->notify_fd.raw);
        if (((const lpr_event_backend_t *)state)->subtype == LPR_EVENT_BACKEND_EVENTFD)
            LPR_EXEC_ADD_NATIVE(((const lpr_event_backend_t *)state)->counter_fd.raw);
        break;
    case LPR_FD_OPS_EPOLL:
        LPR_EXEC_ADD_NATIVE(((const lpr_epoll_backend_t *)state)->wait_fd.raw);
        LPR_EXEC_ADD_NATIVE(((const lpr_epoll_backend_t *)state)->notify_fd.raw);
        break;
    case LPR_FD_OPS_SOCKET:
        LPR_EXEC_ADD_NATIVE(((const lpr_socket_backend_t *)state)->wait_fd.raw);
        LPR_EXEC_ADD_NATIVE(((const lpr_socket_backend_t *)state)->lease_fd.raw);
        break;
    case LPR_FD_OPS_DMABUF:
        LPR_EXEC_ADD_NATIVE(((const lpr_dmabuf_backend_t *)state)->native.raw);
        LPR_EXEC_ADD_NATIVE(((const lpr_dmabuf_backend_t *)state)->lease_fd.raw);
        break;
    case LPR_FD_OPS_SYNC_FILE:
        LPR_EXEC_ADD_NATIVE(
            ((const lpr_sync_file_backend_t *)state)->wait_fd.raw);
        break;
    default:
        break;
    }
#undef LPR_EXEC_ADD_NATIVE
    return count;
}

static void lpr_fork_close_displaced_capabilities(
    uint8_t ops_id, const void *original, const void *prepared)
{
    pacha_fd_t old_fds[LPR_EXEC_BACKEND_NATIVE_FDS];
    pacha_fd_t new_fds[LPR_EXEC_BACKEND_NATIVE_FDS];
    const uint32_t old_count = lpr_exec_backend_native_fds(ops_id, original, old_fds);
    const uint32_t new_count = lpr_exec_backend_native_fds(ops_id, prepared, new_fds);
    for (uint32_t i = 0; i < old_count; ++i) {
        uint32_t j = 0;
        while (j < new_count && new_fds[j] != old_fds[i]) ++j;
        if (j == new_count && (i == 0 || old_fds[i] != old_fds[0]))
            (void)lpr_close_native_fd_if_open((uint32_t)old_fds[i]);
    }
}

static void lpr_exec_unpin(lpr_exec_transaction_t *transaction)
{
    if (transaction == 0 || transaction->pins == 0) return;
    for (uint64_t i = transaction->pin_count; i != 0; --i) {
        lpr_fd_drop_t drop;
        if (lpr_fd_table_unpin(
                &lpr_control_fd_table, &transaction->pins[i - 1u], &drop) == 0 &&
            drop.ready)
        {
            (void)lpr_backend_finish_drop(&drop);
        }
    }
    transaction->pin_count = 0;
}

static int lpr_backend_needs_transfer_lease(uint8_t ops_id, const void *state)
{
    if (state == 0) return 0;
    switch (ops_id) {
    case LPR_FD_OPS_FILED: {
        const lpr_filed_backend_t *backend = state;
        /* Each recipient gets a fresh, connection-owned handle to the same OFD. */
        return backend->handle != 0;
    }
    case LPR_FD_OPS_TTY: {
        const lpr_tty_backend_t *backend = state;
        return backend->handle != 0 &&
            (backend->reserved1 & LPR_BACKEND_TRANSFER_LEASE) == 0;
    }
    case LPR_FD_OPS_DRM: {
        const lpr_drm_backend_t *backend = state;
        return backend->handle != 0 &&
            (backend->reserved1 & LPR_BACKEND_TRANSFER_LEASE) == 0;
    }
    case LPR_FD_OPS_INPUT: {
        const lpr_input_backend_t *backend = state;
        return backend->handle != 0 &&
            (backend->reserved1 & LPR_BACKEND_TRANSFER_LEASE) == 0;
    }
    case LPR_FD_OPS_SOCKET: {
        const lpr_socket_backend_t *backend = state;
        return backend->handle != 0 &&
            (backend->reserved1 & LPR_BACKEND_TRANSFER_LEASE) == 0;
    }
    case LPR_FD_OPS_DMABUF: {
        const lpr_dmabuf_backend_t *backend = state;
        return backend->token != 0 &&
            (backend->reserved0 & LPR_BACKEND_TRANSFER_LEASE) == 0;
    }
    default:
        return 0;
    }
}

static uint32_t lpr_exec_manifest_capability_count(uint8_t ops_id, const void *state)
{
    if (ops_id == LPR_FD_OPS_UNIX) return 1;
    if (ops_id == LPR_FD_OPS_FILED)
        return ((const lpr_filed_backend_t *)state)->handle != 0;
    pacha_fd_t native_fds[LPR_EXEC_BACKEND_NATIVE_FDS];
    uint32_t count = lpr_exec_backend_native_fds(ops_id, state, native_fds);
    if (lpr_backend_needs_transfer_lease(ops_id, state)) {
        /* PRIME exports already have an original-owner lease. Preparing the
         * recipient replaces it, unlike backends that start without a lease. */
        if (ops_id == LPR_FD_OPS_DMABUF &&
            ((const lpr_dmabuf_backend_t *)state)->lease_fd.raw >= 16)
            --count;
        ++count;
    }
    if (ops_id==LPR_FD_OPS_TTY) {
        const lpr_filed_backend_t *metadata=&((const lpr_tty_backend_t*)state)->metadata;
        if (metadata->active && metadata->lease_fd.raw<16) ++count;
    }
    return count;
}

static int lpr_duplicate_manifest_capability(
    lpr_exec_transaction_t *transaction,
    uint32_t pin_index,
    pacha_fd_t source_fd,
    pacha_fd_t *out_fd)
{
    if (transaction == 0 || out_fd == 0 || source_fd < 16)
        return -LPR_LINUX_EBADF;
    struct pacha_fd_info info;
    lpr_memset(&info, 0, sizeof(info));
    if (!lpr_native_fd_info((uint64_t)(uint32_t)source_fd, &info) ||
        (info.rights & PACHA_FD_RIGHT_DUP) == 0)
        return -LPR_LINUX_EBADF;
    const int64_t duplicate = lpr_pacha_syscall4(
        PACHA_FD_SYSCALL_FCNTL,
        (uint64_t)(uint32_t)source_fd,
        PACHA_FD_FCNTL_DUP,
        16,
        info.rights);
    if (duplicate < 16) return (int)lpr_pacha_status_to_errno(duplicate);
    /* PACHA_FD_FCNTL_DUP installs the new capability with an empty flag set.
     * Do not require SET_FLAGS merely to clear CLOEXEC: narrowed dma-buf VMO
     * views deliberately carry DUP and TRANSFER, but no flag-management
     * authority. */
    const int status = lpr_transaction_track_lease(
        transaction, pin_index, (pacha_fd_t)duplicate);
    if (status != 0) {
        (void)lpr_close_native_fd_if_open((uint64_t)(uint32_t)duplicate);
        return status;
    }
    *out_fd = (pacha_fd_t)duplicate;
    return 0;
}

static void lpr_manifest_diag(const char *stage)
{
    static const char prefix[] = "[lpr] manifest failure stage=";
    char line[96];
    size_t length = 0;
    for (size_t i = 0; i < sizeof(prefix) - 1u && length < sizeof(line); ++i) {
        line[length++] = prefix[i];
    }
    for (size_t i = 0; stage[i] != '\0' && length < sizeof(line) - 1u; ++i) {
        line[length++] = stage[i];
    }
    if (length < sizeof(line)) {
        line[length++] = '\n';
    }
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_LOG,
        (uint64_t)(uintptr_t)line,
        length);
}

static char *lpr_manifest_diag_append_text(
    char *out,
    const char *end,
    const char *text)
{
    if (out == 0 || end == 0 || text == 0) return out;
    while (out < end && *text != '\0') *out++ = *text++;
    return out;
}

static char *lpr_manifest_diag_append_i64(
    char *out,
    const char *end,
    int64_t value)
{
    char digits[20];
    uint64_t count = 0;
    uint64_t magnitude = (uint64_t)value;
    if (value < 0) {
        if (out < end) *out++ = '-';
        magnitude = (~magnitude) + 1u;
    }
    do {
        digits[count++] = (char)('0' + magnitude % 10u);
        magnitude /= 10u;
    } while (magnitude != 0 && count < sizeof(digits));
    while (out < end && count != 0) *out++ = digits[--count];
    return out;
}

static void lpr_manifest_filed_diag(
    const char *stage,
    uint32_t pin_index,
    const lpr_filed_backend_t *backend,
    int64_t status)
{
    if (stage == 0 || backend == 0) return;
    char line[512];
    char *out = line;
    const char *end = line + sizeof(line);
    out = lpr_manifest_diag_append_text(
        out, end, "[lpr-fork-filed] native_pid=");
    out = lpr_manifest_diag_append_i64(
        out, end, lpr_pacha_syscall0(PACHAOS_SYSCALL_GETPID));
    out = lpr_manifest_diag_append_text(out, end, " native_tid=");
    out = lpr_manifest_diag_append_i64(
        out, end, lpr_pacha_syscall0(PACHAOS_SYSCALL_GETTID));
    out = lpr_manifest_diag_append_text(out, end, " linux_pid=");
    out = lpr_manifest_diag_append_i64(out, end, lpr_linux_current_pid);
    out = lpr_manifest_diag_append_text(out, end, " stage=");
    out = lpr_manifest_diag_append_text(out, end, stage);
    out = lpr_manifest_diag_append_text(out, end, " pin=");
    out = lpr_manifest_diag_append_i64(out, end, pin_index);
    out = lpr_manifest_diag_append_text(out, end, " handle=");
    out = lpr_manifest_diag_append_i64(out, end, (int64_t)backend->handle);
    out = lpr_manifest_diag_append_text(out, end, " lease_fd=");
    out = lpr_manifest_diag_append_i64(out, end, backend->lease_fd.raw);
    out = lpr_manifest_diag_append_text(out, end, " transfer=");
    out = lpr_manifest_diag_append_i64(
        out,
        end,
        (backend->reserved2 & LPR_BACKEND_TRANSFER_LEASE) != 0);
    out = lpr_manifest_diag_append_text(out, end, " status=");
    out = lpr_manifest_diag_append_i64(out, end, status);
    if (out < end) *out++ = '\n';
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_LOG,
        (uint64_t)(uintptr_t)line,
        (uint64_t)(out - line));
}

static const char *lpr_manifest_backend_stage(uint8_t ops_id)
{
    switch (ops_id) {
    case LPR_FD_OPS_FILED: return "backend-filed";
    case LPR_FD_OPS_TTY: return "backend-tty";
    case LPR_FD_OPS_DRM: return "backend-drm";
    case LPR_FD_OPS_INPUT: return "backend-input";
    case LPR_FD_OPS_SOCKET: return "backend-socket";
    case LPR_FD_OPS_DMABUF: return "backend-dmabuf";
    case LPR_FD_OPS_AUDIO: return "backend-audio";
    case LPR_FD_OPS_PIPE: return "backend-pipe";
    case LPR_FD_OPS_EVENT: return "backend-event";
    case LPR_FD_OPS_EPOLL: return "backend-epoll";
    case LPR_FD_OPS_SYNC_FILE: return "backend-sync-file";
    case LPR_FD_OPS_UNIX: return "backend-unix";
    default: return "backend-unknown";
    }
}

static int lpr_prepare_backend_record(
    lpr_exec_transaction_t *transaction,
    uint32_t pin_index,
    int fork_snapshot,
    uint8_t ops_id,
    const void *original_state,
    void *prepared_state)
{
    if (transaction == 0 || original_state == 0 || prepared_state == 0)
        return -LPR_LINUX_EFAULT;
    int status = 0;
    if (ops_id==LPR_FD_OPS_TTY && ((const lpr_tty_backend_t*)original_state)->metadata.active) {
        status=lpr_prepare_backend_record(transaction,pin_index,fork_snapshot,LPR_FD_OPS_FILED,
            &((const lpr_tty_backend_t*)original_state)->metadata,
            &((lpr_tty_backend_t*)prepared_state)->metadata);
        if (status) return status;
    }
    if (ops_id == LPR_FD_OPS_UNIX) {
        /* Pins keep the real backend alive; the snapshot's native numbers
         * and adoption lock are not independent objects we may consume. */
        const lpr_fd_pin_t *pin = &transaction->pins[pin_index];
        lpr_fd_table_lock(&lpr_control_fd_table);
        lpr_backend_record_t *backend = &lpr_control_fd_table.backends[pin->backend_index];
        struct lpr_unix_socket *socket = backend->active && backend->generation == pin->backend_generation ?
            backend->state : NULL;
        lpr_fd_table_unlock(&lpr_control_fd_table);
        if (!socket) return -LPR_LINUX_EBADF;
        status = lpr_unix_socket_handoff(socket, prepared_state);
        if (status) return status;
        struct lpr_unix_socket *record = prepared_state;
        if (fork_snapshot) record->readiness = socket->readiness;
        status = lpr_transaction_track_lease(transaction, pin_index, record->handoff_fd);
        if (status) {
            (void)lpr_close_native_fd_if_open((uint32_t)record->handoff_fd);
            record->handoff_fd = -1;
        }
        return status;
    }
    if (ops_id == LPR_FD_OPS_SOCKET) {
        lpr_socket_backend_t *record = prepared_state;
        /* exec/SCM transfers never serialize an address into a fresh image.
         * A fork inherits the RO VMO mapping but not another thread's lock. */
        if (!fork_snapshot) record->readiness_address = 0;
        record->readiness_lock = 0;
        record->poll_watch = 0;
    }
    if (lpr_backend_needs_transfer_lease(ops_id, original_state)) {
        pacha_fd_t lease_fd = -1;
        pacha_fd_t remote_lease_fd = -1;
        status = ops_id == LPR_FD_OPS_FILED ?
            lpr_filed_lease_pair(&lease_fd, &remote_lease_fd) :
            lpr_native_wait_pair(&lease_fd, &remote_lease_fd);
        uint64_t handle = 0;
        if (status == 0) {
            switch (ops_id) {
            case LPR_FD_OPS_FILED:
#if defined(LPR_EXEC_DIAG) && LPR_EXEC_DIAG
                lpr_manifest_filed_diag(
                    "transfer-begin",
                    pin_index,
                    (const lpr_filed_backend_t *)original_state,
                    0);
#endif
                status = (int)lpr_filed_transfer_dup_handle(
                    ((const lpr_filed_backend_t *)original_state)->handle,
                    0,
                    remote_lease_fd,
                    &handle);
                if (!status) remote_lease_fd = -1;
#if defined(LPR_EXEC_DIAG) && LPR_EXEC_DIAG
                lpr_manifest_filed_diag(
                    status == 0 ? "transfer-ready" : "transfer-failed",
                    pin_index,
                    (const lpr_filed_backend_t *)original_state,
                    status);
#endif
                if (status == 0 && handle == 0) status = -LPR_LINUX_EIO;
                break;
            case LPR_FD_OPS_TTY:
                status = (int)lpr_termd_transfer_dup_handle(
                    ((const lpr_tty_backend_t *)original_state)->handle,
                    remote_lease_fd,
                    &handle);
                if (status == 0 && handle !=
                    ((const lpr_tty_backend_t *)original_state)->handle)
                    status = -LPR_LINUX_EIO;
                break;
            case LPR_FD_OPS_DRM:
                status = (int)lpr_drm_transfer_dup_handle(
                    ((const lpr_drm_backend_t *)original_state)->handle,
                    remote_lease_fd,
                    &handle);
                if (status == 0 && handle !=
                    ((const lpr_drm_backend_t *)original_state)->handle)
                    status = -LPR_LINUX_EIO;
                break;
            case LPR_FD_OPS_INPUT:
                status = (int)lpr_input_transfer_dup_handle(
                    ((const lpr_input_backend_t *)original_state)->handle,
                    remote_lease_fd,
                    &handle);
                if (status == 0 && handle !=
                    ((const lpr_input_backend_t *)original_state)->handle)
                    status = -LPR_LINUX_EIO;
                break;
            case LPR_FD_OPS_SOCKET:
                status = (int)lpr_netd_transfer_dup_handle(
                    ((const lpr_socket_backend_t *)original_state)->handle,
                    remote_lease_fd);
                break;
            case LPR_FD_OPS_DMABUF:
                status = (int)lpr_drm_prime_transfer_acquire(
                    ((const lpr_dmabuf_backend_t *)original_state)->token,
                    remote_lease_fd);
                break;
            default:
                status = -LPR_LINUX_EINVAL;
                break;
            }
        }
        if (status == 0)
            status = lpr_transaction_track_lease(
                transaction, pin_index, lease_fd);
        if (status != 0) {
            lpr_manifest_diag(lpr_manifest_backend_stage(ops_id));
            if (ops_id == LPR_FD_OPS_FILED)
                lpr_manifest_filed_diag("prepare-failed", pin_index,
                    (const lpr_filed_backend_t *)original_state, status);
            if (lease_fd >= 16)
                (void)lpr_close_native_fd_if_open(
                    (uint64_t)lease_fd);
            if (remote_lease_fd >= 16)
                (void)lpr_close_native_fd_if_open(
                    (uint64_t)remote_lease_fd);
            return status;
        }
        switch (ops_id) {
        case LPR_FD_OPS_FILED: {
            lpr_filed_backend_t *backend = prepared_state;
            backend->handle = handle;
            backend->lease_handle = handle;
            backend->lease_fd.raw = lease_fd;
            backend->reserved2 |= LPR_BACKEND_TRANSFER_LEASE;
            break;
        }
        case LPR_FD_OPS_TTY: {
            lpr_tty_backend_t *backend = prepared_state;
            backend->lease_fd.raw = lease_fd;
            backend->reserved1 |= LPR_BACKEND_TRANSFER_LEASE;
            break;
        }
        case LPR_FD_OPS_DRM: {
            lpr_drm_backend_t *backend = prepared_state;
            backend->lease_fd.raw = lease_fd;
            backend->reserved1 |= LPR_BACKEND_TRANSFER_LEASE;
            break;
        }
        case LPR_FD_OPS_INPUT: {
            lpr_input_backend_t *backend = prepared_state;
            backend->lease_fd.raw = lease_fd;
            backend->reserved1 |= LPR_BACKEND_TRANSFER_LEASE;
            break;
        }
        case LPR_FD_OPS_SOCKET: {
            lpr_socket_backend_t *backend = prepared_state;
            backend->lease_fd.raw = lease_fd;
            backend->reserved1 |= LPR_BACKEND_TRANSFER_LEASE;
            break;
        }
        case LPR_FD_OPS_DMABUF: {
            lpr_dmabuf_backend_t *backend = prepared_state;
            backend->lease_fd.raw = lease_fd;
            backend->reserved0 |= LPR_BACKEND_TRANSFER_LEASE;
            break;
        }
        default:
            break;
        }
    }
    if (fork_snapshot) return 0;

#define LPR_DUP_MANIFEST_FIELD(original_fd, prepared_fd) do { \
    if ((original_fd) >= 16) { \
        status = lpr_duplicate_manifest_capability( \
            transaction, pin_index, (original_fd), &(prepared_fd)); \
        if (status != 0) return status; \
    } \
} while (0)
    switch (ops_id) {
    case LPR_FD_OPS_CGROUP: {
        const lpr_cgroup_backend_t *original = original_state;
        lpr_cgroup_backend_t *prepared = prepared_state;
        prepared->description_map = 0;
        LPR_DUP_MANIFEST_FIELD(original->description_fd.raw, prepared->description_fd.raw);
        break;
    }
    case LPR_FD_OPS_DEVICE: {
        const lpr_device_backend_t *original = original_state;
        lpr_device_backend_t *prepared = prepared_state;
        prepared->description_map = 0;
        LPR_DUP_MANIFEST_FIELD(original->description_fd.raw, prepared->description_fd.raw);
        break;
    }
    case LPR_FD_OPS_FILED: {
        const lpr_filed_backend_t *original = original_state;
        lpr_filed_backend_t *prepared = prepared_state;
        if (prepared->lease_fd.raw == original->lease_fd.raw &&
            (original->reserved2 & LPR_BACKEND_TRANSFER_LEASE) != 0)
            LPR_DUP_MANIFEST_FIELD(
                original->lease_fd.raw, prepared->lease_fd.raw);
        break;
    }
    case LPR_FD_OPS_SYNC_FILE: {
        const lpr_sync_file_backend_t *original = original_state;
        lpr_sync_file_backend_t *prepared = prepared_state;
        LPR_DUP_MANIFEST_FIELD(
            original->wait_fd.raw, prepared->wait_fd.raw);
        break;
    }
    case LPR_FD_OPS_TTY: {
        const lpr_tty_backend_t *original = original_state;
        lpr_tty_backend_t *prepared = prepared_state;
        LPR_DUP_MANIFEST_FIELD(original->wait_fd.raw, prepared->wait_fd.raw);
        if ((original->reserved1 & LPR_BACKEND_TRANSFER_LEASE) != 0)
            LPR_DUP_MANIFEST_FIELD(
                original->lease_fd.raw, prepared->lease_fd.raw);
        break;
    }
    case LPR_FD_OPS_DRM: {
        const lpr_drm_backend_t *original = original_state;
        lpr_drm_backend_t *prepared = prepared_state;
        LPR_DUP_MANIFEST_FIELD(original->wait_fd.raw, prepared->wait_fd.raw);
        if ((original->reserved1 & LPR_BACKEND_TRANSFER_LEASE) != 0)
            LPR_DUP_MANIFEST_FIELD(
                original->lease_fd.raw, prepared->lease_fd.raw);
        break;
    }
    case LPR_FD_OPS_INPUT: {
        const lpr_input_backend_t *original = original_state;
        lpr_input_backend_t *prepared = prepared_state;
        prepared->ring_address = fork_snapshot ? original->ring_address : 0;
        LPR_DUP_MANIFEST_FIELD(original->ring_fd.raw, prepared->ring_fd.raw);
        LPR_DUP_MANIFEST_FIELD(original->wait_fd.raw, prepared->wait_fd.raw);
        if ((original->reserved1 & LPR_BACKEND_TRANSFER_LEASE) != 0)
            LPR_DUP_MANIFEST_FIELD(
                original->lease_fd.raw, prepared->lease_fd.raw);
        break;
    }
    case LPR_FD_OPS_SOCKET: {
        const lpr_socket_backend_t *original = original_state;
        lpr_socket_backend_t *prepared = prepared_state;
        LPR_DUP_MANIFEST_FIELD(original->wait_fd.raw, prepared->wait_fd.raw);
        if ((original->reserved1 & LPR_BACKEND_TRANSFER_LEASE) != 0)
            LPR_DUP_MANIFEST_FIELD(
                original->lease_fd.raw, prepared->lease_fd.raw);
        break;
    }
    case LPR_FD_OPS_DMABUF: {
        const lpr_dmabuf_backend_t *original = original_state;
        lpr_dmabuf_backend_t *prepared = prepared_state;
        LPR_DUP_MANIFEST_FIELD(original->native.raw, prepared->native.raw);
        if ((original->reserved0 & LPR_BACKEND_TRANSFER_LEASE) != 0)
            LPR_DUP_MANIFEST_FIELD(
                original->lease_fd.raw, prepared->lease_fd.raw);
        break;
    }
    case LPR_FD_OPS_AUDIO: {
        const lpr_audio_backend_t *original = original_state;
        lpr_audio_backend_t *prepared = prepared_state;
        LPR_DUP_MANIFEST_FIELD(original->native.raw, prepared->native.raw);
        break;
    }
    case LPR_FD_OPS_PIPE: {
        const lpr_pipe_backend_t *original = original_state;
        lpr_pipe_backend_t *prepared = prepared_state;
        LPR_DUP_MANIFEST_FIELD(original->native.raw, prepared->native.raw);
        break;
    }
    case LPR_FD_OPS_EVENT: {
        const lpr_event_backend_t *original = original_state;
        lpr_event_backend_t *prepared = prepared_state;
        LPR_DUP_MANIFEST_FIELD(original->wait_fd.raw, prepared->wait_fd.raw);
        LPR_DUP_MANIFEST_FIELD(original->notify_fd.raw, prepared->notify_fd.raw);
        if (original->subtype == LPR_EVENT_BACKEND_EVENTFD) {
            prepared->counter_map = 0;
            LPR_DUP_MANIFEST_FIELD(original->counter_fd.raw, prepared->counter_fd.raw);
        }
        break;
    }
    case LPR_FD_OPS_EPOLL: {
        const lpr_epoll_backend_t *original = original_state;
        lpr_epoll_backend_t *prepared = prepared_state;
        LPR_DUP_MANIFEST_FIELD(original->wait_fd.raw, prepared->wait_fd.raw);
        LPR_DUP_MANIFEST_FIELD(original->notify_fd.raw, prepared->notify_fd.raw);
        break;
    }
    default:
        break;
    }
#undef LPR_DUP_MANIFEST_FIELD
    return 0;
}

static int lpr_prepare_manifest_filesystem(filed_exec_path_t *exec)
{
    lpr_fd_arrays_init();
    lpr_cwd_init();
    /* Adopt inherited cwd and FILED backends before copying either into the
     * manifest or EXEC request. The RPC's late bind cannot fix a snapshot. */
    const int64_t status = lpr_filed_endpoint_ready();
    if (status) return (int)status;
    exec->dir_handle = lpr_cwd_handle;
    return 0;
}

static int lpr_prepare_manifest_impl(
    filed_exec_path_t *exec,
    lpr_exec_transaction_t *transaction,
    int fork_snapshot)
{
    if (exec == 0 || transaction == 0) return -LPR_LINUX_EFAULT;
    lpr_memset(transaction, 0, sizeof(*transaction));
    transaction->manifest_fd = -1;
    transaction->cwd_lease_fd = -1;
    transaction->supervisor_bootstrap_fd = -1;
    const int binding_status = lpr_prepare_manifest_filesystem(exec);
    if (binding_status) return (int)binding_status;
    /* execve keeps the caller's seccomp state; a fork child inherits it with
     * its memory instead (lpr_seccomp_after_fork_child). */
    if (!fork_snapshot) (void)lpr_seccomp_exec_hold(&transaction->seccomp);
    if (lpr_cwd_handle != 0) {
        pacha_fd_t remote_lease_fd = -1;
        int status = lpr_filed_lease_pair(
            &transaction->cwd_lease_fd,
            &remote_lease_fd);
        if (status != 0) {
            lpr_manifest_diag("cwd-wait-pair");
            return status;
        }
        const int64_t dup_status = lpr_filed_transfer_dup_handle(
            lpr_cwd_handle,
            0,
            remote_lease_fd,
            &transaction->cwd_handle);
        if (!dup_status) remote_lease_fd = -1;
        if (dup_status != 0 || transaction->cwd_handle == 0) {
            (void)lpr_close_native_fd_if_open(
                (uint64_t)transaction->cwd_lease_fd);
            (void)lpr_close_native_fd_if_open(
                (uint64_t)remote_lease_fd);
            transaction->cwd_lease_fd = -1;
            transaction->cwd_handle = 0;
            lpr_manifest_diag("cwd-transfer");
            return dup_status != 0 ? (int)dup_status : -LPR_LINUX_EIO;
        }
    }

    const uint64_t capacity = lpr_fd_table_capacity;
    lpr_manifest_layout_t maximum;
    if (capacity == 0 || capacity > UINT64_MAX / 256u ||
        lpr_manifest_layout(
            capacity, capacity, capacity * 3u + 1u,
            capacity * 256u, transaction->seccomp.bytes, &maximum) != 0)
    {
        return -LPR_LINUX_E2BIG;
    }
    const uint64_t scratch_offset = lpr_align_up_4096(maximum.byte_size);
    const uint64_t scratch_bytes_per_fd =
        sizeof(lpr_manifest_entry_t) + sizeof(lpr_fd_pin_t) +
        3u * sizeof(lpr_prepared_lease_t) +
        LPR_EXEC_BACKEND_SNAPSHOT_BYTES;
    if (scratch_offset == 0 || scratch_bytes_per_fd == 0 ||
        capacity > (UINT64_MAX - scratch_offset) /
            scratch_bytes_per_fd)
    {
        return -LPR_LINUX_E2BIG;
    }
    const uint64_t map_bytes = lpr_align_up_4096(
        scratch_offset + capacity * scratch_bytes_per_fd);
    if (map_bytes == 0) return -LPR_LINUX_E2BIG;
    const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_DUP |
        PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SET_FLAGS |
        PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    const int64_t manifest_fd = lpr_pacha_syscall3(
        PACHAOS_SYSCALL_VMO_CREATE, map_bytes, rights, 0);
    if (manifest_fd < 16) {
        lpr_manifest_diag("vmo-create");
        return (int)lpr_pacha_status_to_errno(manifest_fd);
    }
    const int64_t mapped = lpr_pacha_syscall6(
        PACHAOS_SYSCALL_MMAP, (uint64_t)(uint32_t)manifest_fd, 0, map_bytes,
        PACHAOS_PROT_READ | PACHAOS_PROT_WRITE, PACHAOS_MMAP_SHARED, 0);
    if (mapped < 4096) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)manifest_fd);
        lpr_manifest_diag("vmo-map");
        return (int)lpr_pacha_status_to_errno(mapped);
    }
    lpr_zero_bytes((void *)(uintptr_t)mapped, map_bytes);
    transaction->manifest_fd = (pacha_fd_t)manifest_fd;
    transaction->map_bytes = map_bytes;
    transaction->manifest = (lpr_manifest_t *)(uintptr_t)mapped;
    lpr_manifest_entry_t *snapshot_entries =
        (lpr_manifest_entry_t *)((uintptr_t)mapped + scratch_offset);
    transaction->pins = (lpr_fd_pin_t *)(snapshot_entries + capacity);
    transaction->prepared_leases =
        (lpr_prepared_lease_t *)(transaction->pins + capacity);
    transaction->prepared_lease_capacity = capacity * 3u;
    uint8_t *backend_snapshots = (uint8_t *)(
        transaction->prepared_leases + transaction->prepared_lease_capacity);

    uint64_t entry_count = 0;
    lpr_fd_table_lock(&lpr_control_fd_table);
    const uint64_t snapshot_generation = lpr_control_fd_table.generation;
    /* Snapshot admission together with entries, so concurrent prlimit cannot
     * split soft/hard across different policy states. */
    const uint64_t nofile_soft = lpr_control_fd_table.nofile_soft;
    const uint64_t nofile_hard = lpr_control_fd_table.nofile_hard;
    for (uint64_t fd = 0; fd < capacity; ++fd) {
        const int preserve = fork_snapshot ?
            lpr_fork_local_fd_preserve_unlocked(fd) :
            lpr_exec_local_fd_preserve_unlocked(fd);
        if (!preserve) continue;
        const lpr_fd_entry_t *entry = &lpr_control_fd_table.entries[fd];
        lpr_ofd_t *ofd = &lpr_control_fd_table.ofds[entry->ofd_index];
        lpr_backend_record_t *backend =
            ofd->backend.index < lpr_control_fd_table.backend_count ?
                &lpr_control_fd_table.backends[ofd->backend.index] : 0;
        uint64_t ofd_index = transaction->pin_count;
        for (uint64_t i = 0; i < transaction->pin_count; ++i) {
            if (transaction->pins[i].ofd_index == entry->ofd_index &&
                transaction->pins[i].ofd_generation == entry->ofd_generation)
            {
                ofd_index = i;
                break;
            }
        }
        if (ofd_index == transaction->pin_count) {
            const uint64_t backend_bytes = backend != 0 ?
                lpr_exec_backend_record_bytes(backend->ops_id) : 0;
            if (backend == 0 || !backend->active ||
                backend->generation != ofd->backend.generation ||
                backend->state == 0 || backend_bytes == 0 ||
                backend_bytes > LPR_EXEC_BACKEND_SNAPSHOT_BYTES ||
                backend->state_bytes < backend_bytes)
            {
                lpr_fd_table_unlock(&lpr_control_fd_table);
                lpr_exec_unpin(transaction);
                lpr_destroy_exec_transaction(transaction);
                return -LPR_LINUX_EBADF;
            }
            /* Fork itself shares an OFD even before the first SCM_RIGHTS
             * send. Publish its flag storage before copying the snapshot;
             * doing this afterwards would create independent descriptions. */
            if (fork_snapshot && backend->ops_id == LPR_FD_OPS_DEVICE) {
                const int status = lpr_device_description_ensure_locked(backend->state);
                if (status) {
                    lpr_fd_table_unlock(&lpr_control_fd_table);
                    lpr_exec_unpin(transaction);
                    lpr_destroy_exec_transaction(transaction);
                    return status;
                }
            }
            ofd->pin_count++;
            lpr_fd_pin_t *pin = &transaction->pins[transaction->pin_count++];
            lpr_memset(pin, 0, sizeof(*pin));
            pin->fd = (uint32_t)fd;
            pin->fd_flags = entry->fd_flags;
            pin->access_mode = ofd->access_mode;
            pin->effective_rights = entry->effective_rights;
            pin->status_flags = ofd->status_flags;
            pin->ofd_index = entry->ofd_index;
            pin->ofd_generation = entry->ofd_generation;
            pin->backend_index = ofd->backend.index;
            pin->backend_generation = ofd->backend.generation;
            pin->ops_id = backend->ops_id;
            pin->offset = ofd->offset;
            pin->state = backend_snapshots +
                ofd_index * LPR_EXEC_BACKEND_SNAPSHOT_BYTES;
            lpr_memcpy(pin->state, backend->state, (size_t)backend_bytes);
        }
        snapshot_entries[entry_count++] = (lpr_manifest_entry_t){
            .fd = (uint32_t)fd,
            .ofd_index = (uint32_t)ofd_index,
            .ofd_generation = entry->ofd_generation,
            .fd_flags = entry->fd_flags,
            .state = LPR_MANIFEST_ENTRY_OPEN,
            .effective_rights = entry->effective_rights,
        };
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);

    uint64_t record_bytes = 0;
    uint64_t capability_count = transaction->cwd_lease_fd >= 16 ? 1u : 0u;
    for (uint64_t i = 0; i < transaction->pin_count; ++i) {
        record_bytes += lpr_exec_backend_record_bytes(transaction->pins[i].ops_id);
        capability_count += lpr_exec_manifest_capability_count(
            transaction->pins[i].ops_id,
            transaction->pins[i].state);
    }
    lpr_manifest_layout_t layout;
    if (lpr_manifest_layout(entry_count, transaction->pin_count,
            capability_count, record_bytes, transaction->seccomp.bytes, &layout) != 0 ||
        lpr_manifest_begin(transaction->manifest, map_bytes, &layout,
            entry_count, transaction->pin_count, capability_count, record_bytes,
            transaction->seccomp.filter_count, transaction->seccomp.bytes) != 0)
    {
        lpr_exec_unpin(transaction);
        lpr_destroy_exec_transaction(transaction);
        return -LPR_LINUX_E2BIG;
    }
    lpr_manifest_t *manifest = transaction->manifest;
    manifest->transaction_id = lpr_next_request_id(&lpr_request_id);
    manifest->generation = snapshot_generation;
    lpr_linux_rlimits_init();
    manifest->memlock_soft = lpr_linux_rlimits[LPR_LINUX_RLIMIT_MEMLOCK].cur;
    manifest->memlock_hard = lpr_linux_rlimits[LPR_LINUX_RLIMIT_MEMLOCK].max;
    manifest->nofile_soft = nofile_soft;
    manifest->nofile_hard = nofile_hard;
    manifest->linux_pid = (uint64_t)(uint32_t)lpr_linux_current_pid;
    manifest->linux_ppid = (uint64_t)(uint32_t)lpr_linux_current_ppid;
    manifest->linux_sid = (uint64_t)(uint32_t)lpr_linux_current_sid;
    manifest->linux_pgrp = (uint64_t)(uint32_t)lpr_linux_current_pgrp;
    manifest->linux_next_pid = (uint64_t)(uint32_t)lpr_linux_next_pid;
    manifest->signal_mask =
        lpr_linux_signal_mask & ~lpr_linux_unblockable_signal_mask();
    manifest->signal_ignored_mask =
        lpr_linux_ignored_signal_mask() & ~lpr_linux_unblockable_signal_mask();
    manifest->seccomp_mode = transaction->seccomp.mode;
    lpr_seccomp_exec_write(&transaction->seccomp, lpr_manifest_seccomp(manifest));
    manifest->cwd_handle = transaction->cwd_handle;
    manifest->cwd_capability_index = transaction->cwd_lease_fd >= 16 ? 0u : UINT64_MAX;
    if (lpr_supervisor_enabled) {
        lprs_process_state_t state;
        if (lpr_supervisor_get_state(&state) == 0) manifest->owner_generation = state.generation;
        manifest->flags |= LPR_MANIFEST_FLAG_SUPERVISOR;
        manifest->supervisor_token = lpr_supervisor_token;
        manifest->supervisor_bootstrap_fd = LPR_SUPERVISOR_ENDPOINT_FD;
    }
    if (lpr_manifest_checked && lpr_process_manifest.ctty[0] != 0) {
        const uint64_t ctty_len = lpr_strnlen(
            lpr_process_manifest.ctty, sizeof(lpr_process_manifest.ctty));
        if (ctty_len < sizeof(manifest->ctty))
            lpr_memcpy(manifest->ctty, lpr_process_manifest.ctty, (size_t)ctty_len + 1u);
    }
    lpr_memcpy(lpr_manifest_entries(manifest), snapshot_entries,
        (size_t)(entry_count * sizeof(*snapshot_entries)));
    lpr_manifest_ofd_t *ofds = lpr_manifest_ofds(manifest);
    lpr_manifest_capability_t *capabilities = lpr_manifest_capabilities(manifest);
    uint8_t *records = (uint8_t *)manifest + manifest->record_offset;
    uint64_t record_cursor = 0;
    uint64_t capability_cursor = 0;
    if (transaction->cwd_lease_fd >= 16) {
        struct pacha_fd_info info;
        lpr_memset(&info, 0, sizeof(info));
        if (!lpr_native_fd_info(
                (uint64_t)transaction->cwd_lease_fd, &info))
        {
            lpr_exec_unpin(transaction);
            lpr_destroy_exec_transaction(transaction);
            return -LPR_LINUX_EBADF;
        }
        capabilities[capability_cursor] = (lpr_manifest_capability_t){
            .ordinal = (uint32_t)capability_cursor,
            .flags = LPR_MANIFEST_CAPABILITY_CWD_LEASE,
            .native_fd = (uint64_t)transaction->cwd_lease_fd,
            .rights = info.rights,
        };
        capability_cursor++;
    }
    for (uint64_t i = 0; i < transaction->pin_count; ++i) {
        const lpr_fd_pin_t *pin = &transaction->pins[i];
        const uint64_t bytes = lpr_exec_backend_record_bytes(pin->ops_id);
        void *record = records + record_cursor;
        lpr_memcpy(record, pin->state, (size_t)bytes);
        const int prepare_status = lpr_prepare_backend_record(
            transaction,
            (uint32_t)i,
            fork_snapshot,
            pin->ops_id,
            pin->state,
            record);
        if (prepare_status != 0) {
            lpr_manifest_diag(lpr_manifest_backend_stage(pin->ops_id));
            lpr_exec_unpin(transaction);
            lpr_destroy_exec_transaction(transaction);
            return prepare_status;
        }
        pacha_fd_t native_fds[LPR_EXEC_BACKEND_NATIVE_FDS];
        const uint32_t native_fd_count =
            lpr_exec_backend_native_fds(pin->ops_id, record, native_fds);
        ofds[i].generation = pin->ofd_generation;
        ofds[i].backend_id = pin->ops_id;
        ofds[i].access_mode = pin->access_mode;
        ofds[i].status_flags = pin->status_flags;
        ofds[i].rights_ceiling = pin->effective_rights;
        ofds[i].offset = pin->offset;
        ofds[i].record_offset = record_cursor;
        ofds[i].record_bytes = (uint32_t)bytes;
        ofds[i].capability_first = (uint32_t)capability_cursor;
        ofds[i].capability_count = (uint16_t)native_fd_count;
        record_cursor += bytes;
        for (uint32_t ni = 0; ni < native_fd_count; ++ni) {
            const pacha_fd_t native_fd = native_fds[ni];
            struct pacha_fd_info info;
            lpr_memset(&info, 0, sizeof(info));
            if (!lpr_native_fd_info((uint64_t)native_fd, &info)) {
                lpr_exec_unpin(transaction);
                lpr_destroy_exec_transaction(transaction);
                return -LPR_LINUX_EBADF;
            }
            capabilities[capability_cursor] = (lpr_manifest_capability_t){
                .ordinal = (uint32_t)capability_cursor,
                .native_fd = (uint64_t)native_fd,
                .rights = info.rights,
            };
            capability_cursor++;
        }
    }
    if (record_cursor != record_bytes || capability_cursor != capability_count) {
        lpr_manifest_diag(
            record_cursor != record_bytes ? "layout-record" :
            capability_cursor < capability_count ? "layout-capability-short" :
            "layout-capability-long");
        lpr_exec_unpin(transaction);
        lpr_destroy_exec_transaction(transaction);
        return -LPR_LINUX_EIO;
    }
    if (lpr_supervisor_enabled && !fork_snapshot) {
        void *page = 0;
        const pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
        lpr_boot_diagnostic_emit("exec-supervisor-prepare-enter", page_fd,
            transaction->manifest_fd, 0, 0, 0);
#endif
        const int64_t status = page_fd < 16 ? page_fd :
            lpr_process_client_prepare_exec(&lpr_request_id, lpr_pacha_status_to_errno,
                lpr_supervisor_token, page_fd, page, &transaction->supervisor_bootstrap_fd);
        if (page_fd >= 16) lpr_destroy_standalone_wire_page(page_fd, page);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
        lpr_boot_diagnostic_emit("exec-supervisor-prepare-return", page_fd,
            transaction->supervisor_bootstrap_fd, 0, status, status);
#endif
        if (status != 0) {
            lpr_destroy_exec_transaction(transaction);
            return (int)status;
        }
        transaction->supervisor_exec_prepared = 1;
        manifest->supervisor_bootstrap_fd = (uint64_t)(uint32_t)transaction->supervisor_bootstrap_fd;
    }
    if (lpr_manifest_seal(manifest, map_bytes) != 0) {
        lpr_manifest_diag("seal");
        lpr_exec_unpin(transaction);
        lpr_destroy_exec_transaction(transaction);
        return -LPR_LINUX_EIO;
    }
    exec->flags |= FILED_EXEC_BOOTSTRAP_FD;
    return 0;
}

static int lpr_prepare_manifest(
    filed_exec_path_t *exec,
    lpr_exec_transaction_t *transaction,
    int fork_snapshot)
{
    return lpr_prepare_manifest_impl(exec, transaction, fork_snapshot);
}

int lpr_prepare_exec_manifest(
    filed_exec_path_t *exec,
    lpr_exec_transaction_t *transaction)
{
    return lpr_prepare_manifest(exec, transaction, 0);
}

int lpr_prepare_fork_manifest(
    filed_exec_path_t *exec,
    lpr_exec_transaction_t *transaction)
{
    return lpr_prepare_manifest(exec, transaction, 1);
}

static void *lpr_fork_manifest_record(
    const lpr_exec_transaction_t *transaction,
    uint64_t index)
{
    if (transaction == 0 || transaction->manifest == 0 ||
        index >= transaction->manifest->ofd_count)
        return 0;
    const lpr_manifest_ofd_t *ofds = lpr_manifest_ofds(transaction->manifest);
    const lpr_manifest_ofd_t *ofd = &ofds[index];
    if (ofd->record_offset > transaction->manifest->record_bytes ||
        ofd->record_bytes > transaction->manifest->record_bytes - ofd->record_offset)
        return 0;
    return (uint8_t *)transaction->manifest +
        transaction->manifest->record_offset + ofd->record_offset;
}

static int lpr_transaction_track_lease(
    lpr_exec_transaction_t *transaction,
    uint32_t pin_index,
    pacha_fd_t fd)
{
    if (transaction == 0 || fd < 16 || transaction->prepared_leases == 0 ||
        transaction->prepared_lease_count >= transaction->prepared_lease_capacity) {
        lpr_emfile_diag("transaction-track-lease",
            transaction ? transaction->prepared_lease_count : 0,
            transaction ? transaction->prepared_lease_capacity : 0, (uint32_t)fd);
        return -LPR_LINUX_EMFILE;
    }
    transaction->prepared_leases[transaction->prepared_lease_count++] =
        (lpr_prepared_lease_t){ .pin_index = pin_index, .fd = fd };
    return 0;
}

void lpr_fork_transaction_rollback(lpr_exec_transaction_t *transaction)
{
    enum { LPR_FORK_PREPARED = 1u, LPR_FORK_COMMITTED = 2u,
        LPR_FORK_ROLLED_BACK = 3u };
    if (transaction == 0 || transaction->fork_state == LPR_FORK_ROLLED_BACK ||
        transaction->fork_state == LPR_FORK_COMMITTED)
        return;
    for (uint64_t i = transaction->prepared_lease_count; i != 0; --i)
        if (transaction->prepared_leases[i - 1u].fd >= 16)
            (void)lpr_close_native_fd_if_open(
                (uint64_t)(uint32_t)transaction->prepared_leases[i - 1u].fd);
    transaction->prepared_lease_count = 0;
    transaction->fork_prepared_count = 0;
    transaction->fork_state = LPR_FORK_ROLLED_BACK;
    if (transaction->cwd_lease_fd >= 16)
        (void)lpr_close_native_fd_if_open(
            (uint64_t)transaction->cwd_lease_fd);
    transaction->cwd_lease_fd = -1;
    transaction->cwd_handle = 0;
}

int lpr_fork_transaction_prepare(lpr_exec_transaction_t *transaction)
{
    enum { LPR_FORK_PREPARED = 1u };
    if (transaction != 0 && transaction->fork_state == LPR_FORK_PREPARED &&
        transaction->fork_prepared_count == transaction->pin_count)
        return 0;
    if (transaction == 0 || transaction->manifest == 0 ||
        transaction->pins == 0 || transaction->fork_state != 0)
        return -LPR_LINUX_EINVAL;
    if (transaction->manifest->ofd_count != transaction->pin_count)
        return -LPR_LINUX_EIO;
    for (uint64_t i = 0; i < transaction->pin_count; ++i) {
        const lpr_fd_pin_t *pin = &transaction->pins[i];
        void *prepared_state = lpr_fork_manifest_record(transaction, i);
        if (prepared_state == 0 || pin->state == 0 ||
            lpr_exec_backend_record_bytes(pin->ops_id) == 0)
            return -LPR_LINUX_EIO;
    }
    transaction->fork_state = LPR_FORK_PREPARED;
    transaction->fork_prepared_count = transaction->pin_count;
    return 0;
}

static int lpr_fork_restore_fd_snapshot(lpr_exec_transaction_t *transaction)
{
    lpr_fd_table_t *table = &lpr_control_fd_table;
    lpr_manifest_t *manifest = transaction->manifest;
    const lpr_manifest_entry_t *entries = lpr_manifest_entries(manifest);
    for (uint64_t i = 0; i < manifest->entry_count; ++i) {
        if (entries[i].fd >= table->entry_count ||
            entries[i].ofd_index >= transaction->pin_count)
            return -LPR_LINUX_EIO;
    }

    /* Other parent threads can open/close FDs between preparation and native
     * clone. The prepared leases describe the earlier snapshot, not that
     * later table. Discard only the child's displaced native capabilities;
     * never send service CLOSE against a handle owned by the parent. */
    for (uint32_t i = 0; i < table->backend_count; ++i) {
        lpr_backend_record_t *backend = &table->backends[i];
        if (!backend->active) continue;
        uint64_t pin = 0;
        while (pin < transaction->pin_count &&
            transaction->pins[pin].backend_index != i) ++pin;
        if (pin != transaction->pin_count) continue;
        lpr_fork_close_displaced_capabilities(backend->ops_id, backend->state, 0);
        if (backend->ops_id == LPR_FD_OPS_UNIX)
            lpr_unix_mapping_destroy(&((struct lpr_unix_socket *)backend->state)->mapping);
        if (backend->ops_id == LPR_FD_OPS_DEVICE)
            (void)lpr_device_description_unmap(backend->state);
        (void)lpr_backend_state_free(backend->state, backend->state_bytes);
        lpr_memset(backend, 0, sizeof(*backend));
    }
    for (uint32_t i = 0; i < table->ofd_count; ++i) {
        lpr_ofd_t *ofd = &table->ofds[i];
        uint64_t pin = 0;
        while (pin < transaction->pin_count &&
            transaction->pins[pin].ofd_index != i) ++pin;
        if (pin == transaction->pin_count) {
            lpr_memset(ofd, 0, sizeof(*ofd));
            continue;
        }
        ofd->refcount = 0;
        ofd->closing = 0;
        /* Only this transaction's pin survives: sibling threads do not. */
        ofd->pin_count = 1;
    }
    lpr_memset(table->entries, 0, table->entry_count * sizeof(*table->entries));
    for (uint64_t i = 0; i < manifest->entry_count; ++i) {
        const lpr_manifest_entry_t *entry = &entries[i];
        const lpr_fd_pin_t *pin = &transaction->pins[entry->ofd_index];
        table->entries[entry->fd] = (lpr_fd_entry_t){
            .active = 1, .fd_flags = entry->fd_flags,
            .ofd_index = pin->ofd_index, .ofd_generation = pin->ofd_generation,
            .effective_rights = entry->effective_rights,
        };
        table->ofds[pin->ofd_index].refcount++;
    }
    return 0;
}

int lpr_fork_transaction_commit_child(lpr_exec_transaction_t *transaction)
{
    enum { LPR_FORK_PREPARED = 1u, LPR_FORK_COMMITTED = 2u };
    if (transaction != 0 && transaction->fork_state == LPR_FORK_COMMITTED)
        return 0;
    if (transaction == 0 || transaction->fork_state != LPR_FORK_PREPARED ||
        transaction->fork_prepared_count != transaction->pin_count)
        return -LPR_LINUX_EINVAL;
    for (uint64_t i = 0; i < transaction->pin_count; ++i) {
        const lpr_fd_pin_t *pin = &transaction->pins[i];
        if (pin->ofd_index >= lpr_control_fd_table.ofd_count) return -LPR_LINUX_EIO;
        const lpr_ofd_t *ofd = &lpr_control_fd_table.ofds[pin->ofd_index];
        if (!ofd->active || ofd->generation != pin->ofd_generation ||
            lpr_ofd_ops_id(ofd) != pin->ops_id ||
            lpr_backend_state_from_ofd(ofd) == 0 ||
            lpr_fork_manifest_record(transaction, i) == 0)
            return -LPR_LINUX_EIO;
    }
    if (lpr_fork_restore_fd_snapshot(transaction) != 0)
        return -LPR_LINUX_EIO;
    for (uint64_t i = 0; i < transaction->pin_count; ++i) {
        const lpr_fd_pin_t *pin = &transaction->pins[i];
        lpr_ofd_t *ofd = &lpr_control_fd_table.ofds[pin->ofd_index];
        void *state = lpr_backend_state_from_ofd(ofd);
        const void *prepared = lpr_fork_manifest_record(transaction, i);
        if (pin->ops_id == LPR_FD_OPS_UNIX)
            lpr_unix_mapping_destroy(&((struct lpr_unix_socket *)state)->mapping);
        /* Native fork inherited the original descriptors as well as the
         * prepared ones. Replacing the record must relinquish the child's
         * displaced ownership, without issuing CLOSE for the parent's OFD. */
        lpr_fork_close_displaced_capabilities(pin->ops_id, state, prepared);
        lpr_memcpy(
            state,
            prepared,
            (size_t)lpr_exec_backend_record_bytes(pin->ops_id));
    }
    if (transaction->cwd_handle != 0) {
        if (lpr_cwd_lease_fd >= 16)
            (void)lpr_close_native_fd_if_open(
                (uint64_t)lpr_cwd_lease_fd);
        lpr_cwd_handle = transaction->cwd_handle;
        lpr_cwd_lease_handle = transaction->cwd_handle;
        lpr_cwd_lease_fd = transaction->cwd_lease_fd;
    }
    transaction->cwd_handle = 0;
    transaction->cwd_lease_fd = -1;
    transaction->prepared_lease_count = 0;
    transaction->fork_prepared_count = 0;
    transaction->fork_state = LPR_FORK_COMMITTED;
    return 0;
}

int lpr_fork_transaction_commit_parent(lpr_exec_transaction_t *transaction)
{
    enum { LPR_FORK_PREPARED = 1u, LPR_FORK_COMMITTED = 2u };
    if (transaction != 0 && transaction->fork_state == LPR_FORK_COMMITTED)
        return 0;
    if (transaction == 0 || transaction->fork_state != LPR_FORK_PREPARED ||
        transaction->fork_prepared_count != transaction->pin_count)
        return -LPR_LINUX_EINVAL;
    for (uint64_t i = transaction->prepared_lease_count; i != 0; --i)
        if (transaction->prepared_leases[i - 1u].fd >= 16)
            (void)lpr_close_native_fd_if_open(
                (uint64_t)(uint32_t)transaction->prepared_leases[i - 1u].fd);
    transaction->prepared_lease_count = 0;
    if (transaction->cwd_lease_fd >= 16)
        (void)lpr_close_native_fd_if_open(
            (uint64_t)transaction->cwd_lease_fd);
    transaction->cwd_handle = 0;
    transaction->cwd_lease_fd = -1;
    transaction->fork_prepared_count = 0;
    transaction->fork_state = LPR_FORK_COMMITTED;
    return 0;
}

void lpr_exec_transaction_commit_self(lpr_exec_transaction_t *transaction)
{
    if (transaction == 0) return;

    /* Self-exec cleanup already released source OFD pins before its final
     * queue retirement ACK. Keep this release idempotent for transaction-only
     * cleanup callers; the normal commit path must not recreate a queue here.
     *
     * Prepared leases are the replacement capabilities named by the sealed
     * manifest.  Ownership of those FDs moves to the next LPR image, so this
     * transaction must relinquish them instead of closing them. */
    lpr_exec_unpin(transaction);
    transaction->prepared_lease_count = 0;
    transaction->cwd_handle = 0;
    transaction->cwd_lease_fd = -1;

    if (transaction->manifest != 0 && transaction->map_bytes != 0) {
        (void)lpr_pacha_syscall2(
            PACHAOS_SYSCALL_MUNMAP,
            (uint64_t)(uintptr_t)transaction->manifest,
            transaction->map_bytes);
    }
    if (transaction->manifest_fd >= 16 &&
        transaction->manifest_fd != LPR_BOOTSTRAP_FD)
    {
        (void)lpr_close_native_fd_if_open(
            (uint64_t)(uint32_t)transaction->manifest_fd);
    }
    transaction->manifest_fd = -1;
    transaction->manifest = 0;
    transaction->map_bytes = 0;
    transaction->pins = 0;
    transaction->pin_count = 0;
    transaction->prepared_leases = 0;
    transaction->prepared_lease_capacity = 0;
}

void lpr_destroy_exec_transaction(lpr_exec_transaction_t *transaction)
{
    if (transaction == 0) return;
    lpr_seccomp_exec_release(&transaction->seccomp);
    if (transaction->supervisor_exec_prepared) {
        transaction->supervisor_exec_prepared = 0;
        (void)lpr_supervisor_call_token(LPRS_OP_PROCESS_EXEC_COMMIT_CANCEL,
            lpr_supervisor_token, -1, 0);
    }
    if (transaction->supervisor_bootstrap_fd >= 16)
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE,
            (uint64_t)(uint32_t)transaction->supervisor_bootstrap_fd);
    transaction->supervisor_bootstrap_fd = -1;
    lpr_fork_transaction_rollback(transaction);
    for (uint64_t i = transaction->prepared_lease_count; i != 0; --i)
        if (transaction->prepared_leases != 0 &&
            transaction->prepared_leases[i - 1u].fd >= 16)
            (void)lpr_close_native_fd_if_open(
                (uint64_t)(uint32_t)transaction->prepared_leases[i - 1u].fd);
    transaction->prepared_lease_count = 0;
    lpr_exec_unpin(transaction);
    if (transaction->manifest != 0 && transaction->map_bytes != 0) {
        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP,
            (uint64_t)(uintptr_t)transaction->manifest, transaction->map_bytes);
    }
    if (transaction->manifest_fd >= 16) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE,
            (uint64_t)(uint32_t)transaction->manifest_fd);
    }
    if (transaction->cwd_lease_fd >= 16)
        (void)lpr_close_native_fd_if_open(
            (uint64_t)transaction->cwd_lease_fd);
    transaction->cwd_lease_fd = -1;
    transaction->cwd_handle = 0;
    transaction->manifest_fd = -1;
    transaction->map_bytes = 0;
    transaction->manifest = 0;
    transaction->pins = 0;
}

static void lpr_close_cwd_state(void)
{
    if (!lpr_cwd_handle) return;
    /* A cwd-only child has no FD operation to adopt its escrow first. On
     * failed binding the lease still retires escrow ownership; do not retry
     * a detached numeric handle through the generic RPC fallback. */
    const int64_t status = lpr_filed_endpoint_ready();
    const uint64_t handle = lpr_cwd_handle;
    const pacha_fd_t lease = lpr_cwd_lease_fd;
    lpr_cwd_handle = lpr_cwd_lease_handle = 0;
    lpr_cwd_lease_fd = -1;
    if (lease >= 16) (void)lpr_close_native_fd_if_open((uint64_t)(uint32_t)lease);
    if (!status && handle) (void)lpr_filed_close_handle(handle);
}

int64_t lpr_close_local_state_before_self_exec(lpr_exec_transaction_t *transaction)
{
    lpr_fd_arrays_init();
    for (uint64_t fd = 0; fd < lpr_fd_table_capacity; fd += 1) {
        if (!lpr_runtime_reserved_fd(fd) && lpr_control_fd_active(fd))
            lpr_control_close_fd(fd);
    }
    lpr_close_cwd_state();
    /* Source OFDs stay pinned by the manifest after FD removal. Their final
     * CLOSE may create a queue, so release them before final queue retirement.
     * Keep prepared replacement leases/handoff owned until ACK succeeds. */
    lpr_exec_unpin(transaction);
    return lpr_filed_session_drop();
}

void lpr_linux_prepare_process_exit(uint64_t exit_code)
{
    lpr_browser_diag("exit-prepare", exit_code, lpr_state.thread_count, 0);
    lpr_trace_process_event("exit_prepare", exit_code, 0, 0);
    /* Closing the shared FD table while siblings still execute lets an
     * otherwise normal exit become EBADF/fatal errors in those threads.
     * Native PROCESS_EXIT stops every thread before dropping capabilities;
     * service session/lease HANGUP handlers then reclaim remote ownership.
     * Do not take userland cleanup locks that an exiting sibling may hold.
     * thread_count can overestimate after joinable exits, which is safe here. */
    if (__atomic_load_n(&lpr_state.thread_count, __ATOMIC_ACQUIRE) > 1u)
        return;
    lpr_fd_arrays_init();
    for (uint64_t fd = 0; fd < lpr_fd_table_capacity; ++fd)
        if (!lpr_runtime_reserved_fd(fd) && lpr_control_fd_active(fd))
            lpr_control_close_fd(fd);
    lpr_close_cwd_state();
    lpr_filed_session_drop();
}

static int lpr_restore_exec_bootstrap_fd(
    pacha_fd_t backup_fd,
    const struct pacha_fd_info *backup_info)
{
    if (backup_fd < 16 || backup_info == 0) return -LPR_LINUX_EBADF;
    const int64_t restored_fd = lpr_pacha_syscall4(
        PACHA_FD_SYSCALL_FCNTL,
        (uint64_t)(uint32_t)backup_fd,
        PACHA_FD_FCNTL_DUP,
        LPR_BOOTSTRAP_FD,
        backup_info->rights);
    if (restored_fd != LPR_BOOTSTRAP_FD) {
        if (restored_fd >= 16) {
            (void)lpr_pacha_syscall1(
                PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)restored_fd);
        }
        return -LPR_LINUX_EIO;
    }
    const uint64_t flag_mask = PACHA_FD_FLAG_CLOEXEC |
        PACHA_FD_FLAG_NONBLOCK | PACHA_FD_FLAG_INHERIT |
        PACHA_FD_FLAG_PRIVATE;
    const int64_t flag_status = lpr_pacha_syscall4(
        PACHA_FD_SYSCALL_FCNTL,
        LPR_BOOTSTRAP_FD,
        PACHA_FD_FCNTL_SET_FLAGS,
        backup_info->flags,
        flag_mask);
    if (flag_status != 0) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, LPR_BOOTSTRAP_FD);
        return (int)lpr_pacha_status_to_errno(flag_status);
    }
    return 0;
}

int lpr_install_exec_bootstrap_fd(pacha_fd_t bootstrap_fd)
{
    /* A dynamic donor is consumed only on success. Failure always leaves
     * it with the caller, including failures after replacing the slot. */
    if (bootstrap_fd < 16) {
        return -LPR_LINUX_EBADF;
    }
    struct pacha_fd_info info;
    lpr_memset(&info, 0, sizeof(info));
    const int64_t info_status = lpr_pacha_syscall2(
        PACHA_FD_SYSCALL_GET_INFO,
        (uint64_t)(uint32_t)bootstrap_fd,
        (uint64_t)(uintptr_t)&info);
    if (info_status != 0) {
        return (int)lpr_pacha_status_to_errno(info_status);
    }
    const uint64_t flags =
        (info.flags & ~(uint64_t)(PACHA_FD_FLAG_CLOEXEC |
            PACHA_FD_FLAG_INHERIT)) |
        PACHA_FD_FLAG_PRIVATE;
    const uint64_t flag_mask =
        PACHA_FD_FLAG_CLOEXEC |
        PACHA_FD_FLAG_NONBLOCK |
        PACHA_FD_FLAG_INHERIT |
        PACHA_FD_FLAG_PRIVATE;
    if (bootstrap_fd == LPR_BOOTSTRAP_FD) {
        const int64_t flag_status = lpr_pacha_syscall4(
            PACHA_FD_SYSCALL_FCNTL,
            (uint64_t)(uint32_t)bootstrap_fd,
            PACHA_FD_FCNTL_SET_FLAGS,
            flags,
            flag_mask);
        return flag_status == 0 ? 0 : (int)lpr_pacha_status_to_errno(flag_status);
    }
    struct pacha_fd_info backup_info;
    lpr_memset(&backup_info, 0, sizeof(backup_info));
    const int64_t backup_info_status = lpr_pacha_syscall2(
        PACHA_FD_SYSCALL_GET_INFO,
        LPR_BOOTSTRAP_FD,
        (uint64_t)(uintptr_t)&backup_info);
    if (backup_info_status != 0) {
        return (int)lpr_pacha_status_to_errno(backup_info_status);
    }
    const int64_t backup_fd = lpr_pacha_syscall4(
        PACHA_FD_SYSCALL_FCNTL,
        LPR_BOOTSTRAP_FD,
        PACHA_FD_FCNTL_DUP,
        16,
        backup_info.rights);
    if (backup_fd < 16) {
        return (int)lpr_pacha_status_to_errno(backup_fd);
    }
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, LPR_BOOTSTRAP_FD);
    const int64_t dup_fd = lpr_pacha_syscall4(
        PACHA_FD_SYSCALL_FCNTL,
        (uint64_t)(uint32_t)bootstrap_fd,
        PACHA_FD_FCNTL_DUP,
        LPR_BOOTSTRAP_FD,
        info.rights);
    if (dup_fd != LPR_BOOTSTRAP_FD) {
        if (dup_fd >= 16) {
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)dup_fd);
        }
        const int restore_status = lpr_restore_exec_bootstrap_fd(
            (pacha_fd_t)backup_fd, &backup_info);
        (void)lpr_pacha_syscall1(
            PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)backup_fd);
        return restore_status != 0 ? restore_status : -LPR_LINUX_EIO;
    }
    const int64_t flag_status = lpr_pacha_syscall4(
        PACHA_FD_SYSCALL_FCNTL,
        LPR_BOOTSTRAP_FD,
        PACHA_FD_FCNTL_SET_FLAGS,
        flags,
        flag_mask);
    if (flag_status != 0) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, LPR_BOOTSTRAP_FD);
        const int restore_status = lpr_restore_exec_bootstrap_fd(
            (pacha_fd_t)backup_fd, &backup_info);
        (void)lpr_pacha_syscall1(
            PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)backup_fd);
        return restore_status != 0 ? restore_status :
            (int)lpr_pacha_status_to_errno(flag_status);
    }
    (void)lpr_pacha_syscall1(
        PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)backup_fd);
    (void)lpr_pacha_syscall1(
        PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)bootstrap_fd);
    return 0;
}

static void exec_put64(uint8_t *p, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i) p[i] = (uint8_t)(value >> (8 * i));
}

extern const struct personality_lpr_note lpr_personality_note;

/* The variant an exec runs under: an explicit request, otherwise this
 * runtime's own, so a Linux exec never falls back to the system default. */
static int exec_variant(const filed_exec_path_t *exec, const char **out, uint64_t *out_bytes)
{
    const char *name;
    uint64_t length;
    if (!filed_exec_string_ref_empty(exec->lpr_variant)) {
        name = filed_exec_string(exec, exec->lpr_variant);
        if (!name) return -LPR_LINUX_EINVAL;
        length = exec->lpr_variant.length - 1;
    } else {
        name = lpr_personality_note.variant;
        length = lpr_strnlen(name, sizeof(lpr_personality_note.variant));
    }
    if (!filed_exec_lpr_variant_valid(name, length)) return -LPR_LINUX_EINVAL;
    *out = name;
    *out_bytes = length + 1;
    return 0;
}

int64_t lpr_filed_exec_self(filed_exec_path_t *exec,
    const lpr_exec_transaction_t *transaction, pacha_fd_t *out_process_fd,
    pacha_fd_t *out_thread_fd, pacha_fd_t *out_manifest_fd)
{
    if (!exec || !transaction || transaction->manifest_fd < 16 ||
        !out_process_fd || !out_thread_fd || !out_manifest_fd)
        return -LPR_LINUX_EFAULT;
    *out_process_fd = *out_thread_fd = *out_manifest_fd = -1;
    if (exec->inherit_fd_count || exec->inherit_handle_count || exec->fd_patch_count)
        return -LPR_LINUX_EINVAL;
    if (exec->argc > (UINT64_MAX - KB2_FILESYSTEM_EXEC_PAYLOAD_SIZE) / 16 ||
        exec->envc > (UINT64_MAX - KB2_FILESYSTEM_EXEC_PAYLOAD_SIZE - exec->argc * 16) / 16)
        return -LPR_LINUX_EOVERFLOW;
    const char *variant = NULL;
    uint64_t variant_bytes = 0;
    const int variant_status = exec_variant(exec, &variant, &variant_bytes);
    if (variant_status) return variant_status;
    const uint64_t array_bytes = (exec->argc + exec->envc) * KB2_FILESYSTEM_EXEC_STRING_SIZE;
    /* Size by what is copied: every reference's bytes, not the source pool,
     * which references may share. */
    uint64_t copy_bytes = 0;
    for (unsigned list = 0; list < 2; ++list) {
        const uint64_t count = list ? exec->envc : exec->argc;
        const filed_exec_string_ref_t *refs = list ? exec->envp : exec->argv;
        for (uint64_t i = 0; i < count; ++i) {
            if (!filed_exec_string_ref_valid(exec, refs[i])) return -LPR_LINUX_EINVAL;
            if (refs[i].length > UINT64_MAX - copy_bytes) return -LPR_LINUX_EOVERFLOW;
            copy_bytes += refs[i].length;
        }
    }
    if (copy_bytes > UINT64_MAX - array_bytes - KB2_FILESYSTEM_EXEC_PAYLOAD_SIZE -
        variant_bytes)
        return -LPR_LINUX_EOVERFLOW;
    const uint64_t bytes = KB2_FILESYSTEM_EXEC_PAYLOAD_SIZE + array_bytes + variant_bytes +
        copy_bytes;
    const uint64_t mapped_bytes = lpr_page_align_up(bytes);
    if (!mapped_bytes) return -LPR_LINUX_EOVERFLOW;
    const int64_t mapped = lpr_pacha_syscall6(PACHAOS_SYSCALL_MMAP, 0, 0,
        mapped_bytes, PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
        PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS, 0);
    if (mapped < 4096) return lpr_pacha_status_to_errno(mapped);
    uint8_t *wire = (void *)(uintptr_t)mapped;
    lpr_memset(wire, 0, KB2_FILESYSTEM_EXEC_PAYLOAD_SIZE);
    exec_put64(wire + KB2_FILESYSTEM_EXEC_PAYLOAD_FLAGS_OFFSET, exec->flags);
    uint64_t cursor = KB2_FILESYSTEM_EXEC_PAYLOAD_SIZE + array_bytes;
    exec_put64(wire + KB2_FILESYSTEM_EXEC_PAYLOAD_LPR_VARIANT_OFFSET_OFFSET, cursor);
    exec_put64(wire + KB2_FILESYSTEM_EXEC_PAYLOAD_LPR_VARIANT_LENGTH_OFFSET, variant_bytes);
    lpr_memcpy(wire + cursor, variant, variant_bytes - 1);
    wire[cursor + variant_bytes - 1] = 0;
    cursor += variant_bytes;
    exec_put64(wire + KB2_FILESYSTEM_EXEC_PAYLOAD_ARGC_OFFSET, exec->argc);
    exec_put64(wire + KB2_FILESYSTEM_EXEC_PAYLOAD_ENVC_OFFSET, exec->envc);
    uint64_t refs_offset = KB2_FILESYSTEM_EXEC_PAYLOAD_SIZE;
    for (unsigned list = 0; list < 2; ++list) {
        const uint64_t count = list ? exec->envc : exec->argc;
        const filed_exec_string_ref_t *refs = list ? exec->envp : exec->argv;
        const size_t off = list ? KB2_FILESYSTEM_EXEC_PAYLOAD_ENVP_OFFSET_OFFSET :
            KB2_FILESYSTEM_EXEC_PAYLOAD_ARGV_OFFSET_OFFSET;
        exec_put64(wire + off, count ? refs_offset : 0);
        exec_put64(wire + off + 8, count * KB2_FILESYSTEM_EXEC_STRING_SIZE);
        for (uint64_t i = 0; i < count; ++i) {
            if (!filed_exec_string_ref_valid(exec, refs[i])) {
                (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, mapped, mapped_bytes);
                return -LPR_LINUX_EINVAL;
            }
            exec_put64(wire + refs_offset, cursor);
            exec_put64(wire + refs_offset + 8, refs[i].length);
            lpr_memcpy(wire + cursor, exec->strings + refs[i].offset, refs[i].length);
            cursor += refs[i].length;
            refs_offset += KB2_FILESYSTEM_EXEC_STRING_SIZE;
        }
    }
    kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_EXEC_SELF,
        .handle = exec->dir_handle, .flags = exec->flags};
    kb2_fs_response_t response;
    pacha_fd_t returned[3];
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_emit("exec-filed-call-enter", bytes,
        transaction->manifest_fd, request.opcode, 0, 0);
#endif
    const int64_t result = lpr_fs_call_many(&request, exec->path, 0, wire,
        bytes, 0, 0, &response, transaction->manifest_fd, returned, 3);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_emit("exec-filed-call-return", bytes,
        transaction->manifest_fd, request.opcode, result, result);
#endif
    (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, mapped, mapped_bytes);
    if (result == -LPR_LINUX_EMFILE)
        lpr_emfile_diag("filed-exec-self-reply", transaction->prepared_lease_count,
            transaction->prepared_lease_capacity, transaction->pin_count);
    if (result) return result;
    if (returned[0] < 16 || returned[1] < 16 || returned[2] < 16) {
        for (unsigned i = 0; i < 3; ++i)
            if (returned[i] >= 16)
                (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, returned[i]);
        return -LPR_LINUX_EIO;
    }
    /* A gated image may only exec_from an image with the same gate. The
     * kernel refuses a change only at EXEC_FROM, after this image has retired
     * its descriptors and cwd; refuse it here while it is still intact. */
    uint64_t own_gate = 0;
    if (lpr_personality_note.flags & PERSONALITY_LPR_NOTE_FLAG_ISOLATED)
        own_gate = 3ull << (2u * (unsigned)lpr_personality_note.isolation_pkey);
    if (own_gate && response.handle != own_gate) {
        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_PROCESS_KILL, returned[0], 1);
        for (unsigned i = 0; i < 3; ++i)
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, returned[i]);
        return -LPR_LINUX_EPERM;
    }
    *out_process_fd = returned[0];
    *out_thread_fd = returned[1];
    *out_manifest_fd = returned[2];
    return 0;
}
