#include "../lpr_filed_internal.h"
#include "../lpr_fd/emfile_diag.h"
#include "../support/browser_diag.h"
#include "allocate.h"
#include "device.h"

#define LPR_BACKEND_SLAB_PAGE_BYTES 4096u
#define LPR_BACKEND_SLAB_SLOT_BYTES 256u
#define LPR_BACKEND_SLAB_SLOT_OFFSET 256u
#define LPR_BACKEND_SLAB_SLOT_COUNT \
    ((LPR_BACKEND_SLAB_PAGE_BYTES - LPR_BACKEND_SLAB_SLOT_OFFSET) / \
        LPR_BACKEND_SLAB_SLOT_BYTES)
#define LPR_BACKEND_SLAB_MAGIC 0x4c505242534c4142ull

typedef struct lpr_backend_slab_page {
    uint64_t magic;
    struct lpr_backend_slab_page *next;
    uint64_t used_bitmap;
    uint32_t used_count;
    uint32_t reserved0;
} lpr_backend_slab_page_t;

_Static_assert(sizeof(lpr_filed_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "filed backend slot");
_Static_assert(sizeof(lpr_device_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "device backend slot");
_Static_assert(sizeof(lpr_tty_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "tty backend slot");
_Static_assert(sizeof(lpr_drm_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "drm backend slot");
_Static_assert(sizeof(lpr_input_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "input backend slot");
_Static_assert(sizeof(lpr_pipe_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "pipe backend slot");
_Static_assert(sizeof(lpr_event_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "event backend slot");
_Static_assert(sizeof(lpr_socket_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "socket backend slot");
_Static_assert(sizeof(lpr_epoll_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "epoll backend slot");
_Static_assert(sizeof(lpr_dmabuf_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "dmabuf backend slot");
_Static_assert(sizeof(lpr_sync_file_backend_t) <= LPR_BACKEND_SLAB_SLOT_BYTES, "sync backend slot");
_Static_assert(LPR_BACKEND_SLAB_SLOT_COUNT <= 64u, "backend slab bitmap capacity");

static lpr_backend_slab_page_t *lpr_backend_slab_pages;
static volatile uint32_t lpr_backend_slab_lock;

static char *lpr_state_checkpoint_append_text(
    char *out, const char *end, const char *text)
{
    while (out < end && text != 0 && *text != 0) {
        *out++ = *text++;
    }
    return out;
}

static char *lpr_state_checkpoint_append_u64(
    char *out, const char *end, uint64_t value)
{
    char digits[20];
    uint64_t count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10u));
        value /= 10u;
    } while (value != 0 && count < sizeof(digits));
    while (out < end && count != 0) {
        *out++ = digits[--count];
    }
    return out;
}

static char *lpr_state_checkpoint_append_i64(
    char *out, const char *end, int64_t value)
{
    uint64_t magnitude = (uint64_t)value;
    if (value < 0) {
        if (out < end) {
            *out++ = '-';
        }
        magnitude = (~magnitude) + 1u;
    }
    return lpr_state_checkpoint_append_u64(out, end, magnitude);
}

void lpr_state_checkpoint_log(const char *source, int64_t status)
{
    lpr_fd_arrays_init();
    const uint32_t open_count =
        lpr_fd_table_open_count(&lpr_control_fd_table);
    const uint32_t live_count =
        lpr_fd_table_live_ofd_count(&lpr_control_fd_table);
    char line[192];
    char *out = line;
    const char *end = line + sizeof(line);
    out = lpr_state_checkpoint_append_text(
        out, end, "[lpr] state_checkpoint source=");
    out = lpr_state_checkpoint_append_text(out, end, source);
    out = lpr_state_checkpoint_append_text(out, end, " open=");
    out = lpr_state_checkpoint_append_u64(out, end, open_count);
    out = lpr_state_checkpoint_append_text(out, end, " live=");
    out = lpr_state_checkpoint_append_u64(out, end, live_count);
    out = lpr_state_checkpoint_append_text(out, end, " filed_status=");
    out = lpr_state_checkpoint_append_i64(out, end, status);
    if (out < end) {
        *out++ = '\n';
    }
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_LOG,
        (uint64_t)(uintptr_t)line,
        (uint64_t)(out - line));
}

static void lpr_backend_slab_acquire(void)
{
    if (__atomic_exchange_n(
            &lpr_backend_slab_lock, 1u, __ATOMIC_ACQUIRE) == 0u)
    {
        return;
    }
    while (__atomic_exchange_n(
            &lpr_backend_slab_lock, 2u, __ATOMIC_ACQUIRE) != 0u)
    {
        (void)lpr_pacha_syscall4(
            PACHA_RUNTIME_SYSCALL_FUTEX_WAIT,
            (uint64_t)(uintptr_t)&lpr_backend_slab_lock,
            2u,
            0, PACHA_WAIT_UNINTERRUPTIBLE);
    }
}

static void lpr_backend_slab_release(void)
{
    if (__atomic_exchange_n(
            &lpr_backend_slab_lock, 0u, __ATOMIC_RELEASE) == 2u)
    {
        (void)lpr_pacha_syscall2(
            PACHA_RUNTIME_SYSCALL_FUTEX_WAKE,
            (uint64_t)(uintptr_t)&lpr_backend_slab_lock,
            1u);
    }
}

uint64_t lpr_backend_state_bytes_for_ops(uint8_t ops_id)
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

static uint32_t lpr_backend_rights(uint8_t ops_id, uint64_t linux_flags)
{
    const uint32_t common = LPR_FD_RIGHT_STAT | LPR_FD_RIGHT_DUP;
    const uint64_t access = linux_flags & LPR_LINUX_O_ACCMODE;
    const uint32_t readable = access != LPR_LINUX_O_WRONLY ? LPR_FD_RIGHT_READ : 0;
    const uint32_t writable = access != LPR_LINUX_O_RDONLY ? LPR_FD_RIGHT_WRITE : 0;
    switch (ops_id) {
    case LPR_FD_OPS_FILED:
        /* O_PATH is a pathname reference, not an O_RDONLY file.  It may be
         * used as a dirfd and queried, but must not acquire local read, write,
         * mmap or ioctl authority merely because its access-mode bits are 0. */
        if (linux_flags & LPR_LINUX_O_PATH)
            return common;
        return common | readable | writable | LPR_FD_RIGHT_MMAP | LPR_FD_RIGHT_IOCTL;
    case LPR_FD_OPS_CGROUP:
        return (linux_flags & LPR_LINUX_O_PATH) ? common : common | readable | writable | LPR_FD_RIGHT_IOCTL;
    case LPR_FD_OPS_DEVICE:
    case LPR_FD_OPS_INSTALL_DISK:
    case LPR_FD_OPS_TTY:
        return common | readable | writable | LPR_FD_RIGHT_IOCTL;
    case LPR_FD_OPS_DRM:
        return common | LPR_FD_RIGHT_READ | LPR_FD_RIGHT_IOCTL | LPR_FD_RIGHT_MMAP;
    case LPR_FD_OPS_AUDIO:
        return common | LPR_FD_RIGHT_WRITE | LPR_FD_RIGHT_IOCTL;
    case LPR_FD_OPS_INPUT:
        return common | LPR_FD_RIGHT_READ | LPR_FD_RIGHT_IOCTL;
    case LPR_FD_OPS_PIPE:
    case LPR_FD_OPS_SOCKET:
        return common | readable | writable | LPR_FD_RIGHT_IOCTL;
    case LPR_FD_OPS_EVENT:
        return common | LPR_FD_RIGHT_READ | LPR_FD_RIGHT_WRITE | LPR_FD_RIGHT_IOCTL;
    case LPR_FD_OPS_EPOLL:
        return common | LPR_FD_RIGHT_IOCTL;
    case LPR_FD_OPS_DMABUF:
        return common | LPR_FD_RIGHT_IOCTL | LPR_FD_RIGHT_MMAP;
    case LPR_FD_OPS_SYNC_FILE:
        return common;
    default:
        return 0;
    }
}

void *lpr_backend_state_alloc(uint64_t state_bytes)
{
    if (state_bytes == 0 || state_bytes > LPR_BACKEND_SLAB_SLOT_BYTES) {
        return 0;
    }
    lpr_backend_slab_acquire();
    lpr_backend_slab_page_t *page = lpr_backend_slab_pages;
    const uint64_t full_bitmap =
        (1ull << LPR_BACKEND_SLAB_SLOT_COUNT) - 1ull;
    while (page != 0 && page->used_bitmap == full_bitmap) {
        page = page->next;
    }
    if (page == 0) {
        const int64_t mapped = lpr_pacha_syscall6(
            PACHAOS_SYSCALL_MMAP,
            0,
            0,
            LPR_BACKEND_SLAB_PAGE_BYTES,
            PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
            PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS,
            0);
        if (mapped < LPR_BACKEND_SLAB_PAGE_BYTES) {
            lpr_backend_slab_release();
            return 0;
        }
        page = (lpr_backend_slab_page_t *)(uintptr_t)mapped;
        lpr_memset(page, 0, LPR_BACKEND_SLAB_SLOT_OFFSET);
        page->magic = LPR_BACKEND_SLAB_MAGIC;
        page->next = lpr_backend_slab_pages;
        lpr_backend_slab_pages = page;
    }

    uint32_t slot = 0;
    while ((page->used_bitmap & (1ull << slot)) != 0) {
        slot++;
    }
    page->used_bitmap |= 1ull << slot;
    page->used_count++;
    void *state = (uint8_t *)page + LPR_BACKEND_SLAB_SLOT_OFFSET +
        (uint64_t)slot * LPR_BACKEND_SLAB_SLOT_BYTES;
    lpr_memset(state, 0, LPR_BACKEND_SLAB_SLOT_BYTES);
    lpr_backend_slab_release();
    return state;
}

int64_t lpr_backend_state_free(void *state, uint64_t state_bytes)
{
    if (state == 0 || state_bytes == 0 ||
        state_bytes > LPR_BACKEND_SLAB_SLOT_BYTES)
    {
        return -LPR_LINUX_EINVAL;
    }
    const uintptr_t address = (uintptr_t)state;
    lpr_backend_slab_page_t *page = (lpr_backend_slab_page_t *)(
        address & ~(uintptr_t)(LPR_BACKEND_SLAB_PAGE_BYTES - 1u));
    const uintptr_t slot_start = (uintptr_t)page + LPR_BACKEND_SLAB_SLOT_OFFSET;
    if (address < slot_start ||
        (address - slot_start) % LPR_BACKEND_SLAB_SLOT_BYTES != 0)
    {
        return -LPR_LINUX_EINVAL;
    }
    const uint32_t slot = (uint32_t)(
        (address - slot_start) / LPR_BACKEND_SLAB_SLOT_BYTES);
    if (slot >= LPR_BACKEND_SLAB_SLOT_COUNT) {
        return -LPR_LINUX_EINVAL;
    }

    lpr_backend_slab_acquire();
    lpr_backend_slab_page_t **link = &lpr_backend_slab_pages;
    while (*link != 0 && *link != page) {
        link = &(*link)->next;
    }
    const uint64_t bit = 1ull << slot;
    if (*link == 0 || page->magic != LPR_BACKEND_SLAB_MAGIC ||
        (page->used_bitmap & bit) == 0 || page->used_count == 0)
    {
        lpr_backend_slab_release();
        return -LPR_LINUX_EINVAL;
    }
    lpr_memset(state, 0, LPR_BACKEND_SLAB_SLOT_BYTES);
    page->used_bitmap &= ~bit;
    page->used_count--;
    /* Retain at most the empty head page for the next short-lived backend.
     * Other empty pages are returned immediately; allocation still zeros slots. */
    const int release_page = page->used_count == 0 && page != lpr_backend_slab_pages;
    if (release_page) {
        *link = page->next;
        page->magic = 0;
    }
    lpr_backend_slab_release();
    return release_page ? lpr_pacha_status_to_errno(lpr_pacha_syscall2(
        PACHAOS_SYSCALL_MUNMAP,
        (uint64_t)(uintptr_t)page,
        LPR_BACKEND_SLAB_PAGE_BYTES)) : 0;
}

void lpr_backend_state_after_fork_child(void)
{
    __atomic_store_n(&lpr_backend_slab_lock, 0u, __ATOMIC_RELEASE);
}

void *lpr_backend_state_from_ofd(const lpr_ofd_t *ofd)
{
    if (ofd == 0 || !ofd->active ||
        ofd->backend.index >= lpr_control_fd_table.backend_count)
    {
        return 0;
    }
    const lpr_backend_record_t *backend =
        &lpr_control_fd_table.backends[ofd->backend.index];
    return backend->active && backend->generation == ofd->backend.generation ?
        backend->state : 0;
}

uint8_t lpr_ofd_ops_id(const lpr_ofd_t *ofd)
{
    if (ofd == 0 || !ofd->active ||
        ofd->backend.index >= lpr_control_fd_table.backend_count)
    {
        return LPR_FD_OPS_NONE;
    }
    const lpr_backend_record_t *backend =
        &lpr_control_fd_table.backends[ofd->backend.index];
    return backend->active && backend->generation == ofd->backend.generation ?
        backend->ops_id : LPR_FD_OPS_NONE;
}

static void *lpr_backend_state_for_fd(uint64_t fd, uint8_t ops_id)
{
    lpr_fd_arrays_init();
    if (fd >= lpr_fd_table_capacity) {
        return 0;
    }
    void *state = 0;
    lpr_fd_table_lock(&lpr_control_fd_table);
    const lpr_fd_entry_t *entry = &lpr_control_fd_table.entries[fd];
    if (entry->active == 1 && entry->ofd_index < lpr_control_fd_table.ofd_count) {
        const lpr_ofd_t *ofd = &lpr_control_fd_table.ofds[entry->ofd_index];
        if (ofd->active && ofd->generation == entry->ofd_generation &&
            lpr_ofd_ops_id(ofd) == ops_id)
        {
            state = lpr_backend_state_from_ofd(ofd);
        }
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);
    return state;
}

lpr_filed_backend_t *lpr_filed_backend(uint64_t fd)
{
    return (lpr_filed_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_FILED);
}

lpr_device_backend_t *lpr_device_backend(uint64_t fd)
{
    return (lpr_device_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_DEVICE);
}

lpr_block_backend_t *lpr_block_backend(uint64_t fd)
{
    return (lpr_block_backend_t *)lpr_backend_state_for_fd(fd,
        LPR_FD_OPS_INSTALL_DISK);
}

lpr_pipe_backend_t *lpr_pipe_backend(uint64_t fd)
{
    return (lpr_pipe_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_PIPE);
}

lpr_event_backend_t *lpr_event_backend(uint64_t fd)
{
    return (lpr_event_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_EVENT);
}

lpr_tty_backend_t *lpr_tty_backend(uint64_t fd)
{
    return (lpr_tty_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_TTY);
}

lpr_drm_backend_t *lpr_drm_backend(uint64_t fd)
{
    return (lpr_drm_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_DRM);
}

lpr_audio_backend_t *lpr_audio_backend(uint64_t fd)
{
    return (lpr_audio_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_AUDIO);
}

lpr_input_backend_t *lpr_input_backend(uint64_t fd)
{
    return (lpr_input_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_INPUT);
}

lpr_dmabuf_backend_t *lpr_dmabuf_backend(uint64_t fd)
{
    return (lpr_dmabuf_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_DMABUF);
}

lpr_sync_file_backend_t *lpr_sync_file_backend(uint64_t fd)
{
    return (lpr_sync_file_backend_t *)lpr_backend_state_for_fd(
        fd, LPR_FD_OPS_SYNC_FILE);
}

lpr_socket_backend_t *lpr_socket_backend(uint64_t fd)
{
    return (lpr_socket_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_SOCKET);
}

lpr_epoll_backend_t *lpr_epoll_backend(uint64_t fd)
{
    return (lpr_epoll_backend_t *)lpr_backend_state_for_fd(fd, LPR_FD_OPS_EPOLL);
}

static int lpr_fd_ops_active(uint64_t fd, uint8_t ops_id)
{
    return lpr_backend_state_for_fd(fd, ops_id) != 0;
}

int lpr_fd_is_filed(uint64_t fd)
{
    return lpr_fd_ops_active(fd, LPR_FD_OPS_FILED);
}

int lpr_linux_device_fd_active(uint64_t fd)
{
    return lpr_fd_ops_active(fd, LPR_FD_OPS_DEVICE);
}

int lpr_linux_tty_fd_active(uint64_t fd)
{
    return lpr_fd_ops_active(fd, LPR_FD_OPS_TTY);
}

int lpr_linux_drm_fd_active(uint64_t fd)
{
    return lpr_fd_ops_active(fd, LPR_FD_OPS_DRM);
}

int lpr_linux_input_fd_active(uint64_t fd)
{
    return lpr_fd_ops_active(fd, LPR_FD_OPS_INPUT);
}

int lpr_linux_dmabuf_fd_active(uint64_t fd)
{
    return lpr_fd_ops_active(fd, LPR_FD_OPS_DMABUF);
}

int lpr_linux_sync_file_fd_active(uint64_t fd)
{
    return lpr_fd_ops_active(fd, LPR_FD_OPS_SYNC_FILE);
}


int lpr_linux_filed_fd_active(uint64_t fd)
{
    return lpr_fd_is_filed(fd);
}

uint64_t lpr_linux_filed_fd_handle(uint64_t fd)
{
    const lpr_filed_backend_t *filed = lpr_filed_backend(fd);
    return filed != 0 ? filed->handle : 0;
}

int lpr_runtime_reserved_fd(uint64_t fd)
{
    return fd == LPR_FILED_ENDPOINT_FD ||
        fd == LPR_NETD_ENDPOINT_FD ||
        fd == LPR_TERMD_TTY_ENDPOINT_FD ||
        fd == LPR_GPUD_DRM_ENDPOINT_FD ||
        fd == LPR_INPUTD_INPUT_ENDPOINT_FD ||
        fd == LPR_BOOTSTRAP_FD ||
        fd == LPR_SUPERVISOR_ENDPOINT_FD ||
        fd == LPR_INSTALL_DISK_ENDPOINT_FD ||
        fd == LPR_INSTALL_MEDIA_ENDPOINT_FD ||
        fd == LPR_INSTALL_ROOT_ENDPOINT_FD;
}

int lpr_native_fd_info(uint64_t fd, struct pacha_fd_info *out)
{
    if (fd < 16 || fd >= PACHAOS_THREAD_SELF_FD || out == 0) {
        return 0;
    }
    lpr_memset(out, 0, sizeof(*out));
    return lpr_pacha_syscall2(
        PACHAOS_SYSCALL_FD_GET_INFO,
        fd,
        (uint64_t)(uintptr_t)out) == 0;
}

int64_t lpr_close_native_fd_if_open(uint64_t fd)
{
    struct pacha_fd_info info;
    if (fd < 16 || fd >= PACHAOS_THREAD_SELF_FD || lpr_runtime_reserved_fd(fd)) {
        return 0;
    }
    if (!lpr_native_fd_info(fd, &info)) {
        return 0;
    }
    return lpr_pacha_status_to_errno(
        lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, fd));
}

int lpr_fd_local_active(uint64_t fd)
{
    return lpr_control_fd_active(fd);
}

uint32_t lpr_pipe_flags_from_info(const struct pacha_fd_info *info)
{
    uint32_t flags = 0;
    const int readable = (info->rights & PACHA_FD_RIGHT_READ) != 0;
    const int writable = (info->rights & PACHA_FD_RIGHT_WRITE) != 0;
    if (readable && writable) {
        flags |= LPR_LINUX_O_RDWR;
    } else if (writable) {
        flags |= LPR_LINUX_O_WRONLY;
    }
    if ((info->flags & PACHA_FD_FLAG_NONBLOCK) != 0) {
        flags |= LPR_LINUX_O_NONBLOCK;
    }
    if ((info->flags & PACHA_FD_FLAG_CLOEXEC) != 0) {
        flags |= LPR_LINUX_O_CLOEXEC;
    }
    return flags;
}

uint16_t lpr_control_fd_flags_from_linux(uint64_t flags)
{
    return (flags & LPR_LINUX_O_CLOEXEC) != 0 ? LPR_FD_ENTRY_CLOEXEC : 0;
}

uint16_t lpr_control_fd_flags_from_fcntl(uint64_t flags)
{
    return (flags & LPR_LINUX_FD_CLOEXEC) != 0 ? LPR_FD_ENTRY_CLOEXEC : 0;
}

uint32_t lpr_control_status_flags_from_linux(uint64_t flags)
{
    uint32_t status = 0;
    if ((flags & LPR_LINUX_O_NONBLOCK) != 0) {
        status |= LPR_OFD_NONBLOCK;
    }
    if ((flags & LPR_LINUX_O_APPEND) != 0) {
        status |= LPR_OFD_APPEND;
    }
    return status;
}

uint32_t lpr_control_status_flags_to_linux(uint32_t status)
{
    uint32_t flags = 0;
    if ((status & LPR_OFD_NONBLOCK) != 0) {
        flags |= LPR_LINUX_O_NONBLOCK;
    }
    if ((status & LPR_OFD_APPEND) != 0) {
        flags |= LPR_LINUX_O_APPEND;
    }
    return flags;
}

uint32_t lpr_control_merge_backend_flags(
    uint32_t old_flags,
    uint16_t fd_flags,
    uint32_t status_flags)
{
    uint32_t flags = old_flags & ~(uint32_t)(
        LPR_LINUX_O_CLOEXEC |
        LPR_LINUX_O_NONBLOCK |
        LPR_LINUX_O_APPEND);
    if ((fd_flags & LPR_FD_ENTRY_CLOEXEC) != 0) {
        flags |= LPR_LINUX_O_CLOEXEC;
    }
    flags |= lpr_control_status_flags_to_linux(status_flags);
    return flags;
}

int lpr_fd_alloc_state(uint8_t ops_id, uint64_t flags,
    uint64_t offset, const void *record, size_t bytes)
{
    if (!record || !bytes || bytes != lpr_backend_state_bytes_for_ops(ops_id))
        return -LPR_LINUX_EINVAL;
    void *state = lpr_backend_state_alloc(bytes);
    if (!state) return -LPR_LINUX_ENOMEM;
    lpr_memcpy(state, record, bytes);
    const lpr_fd_install_t install = {
        .ops_id = ops_id,
        .fd_flags = lpr_control_fd_flags_from_linux(flags),
        .access_mode = (uint16_t)(flags & LPR_LINUX_O_ACCMODE),
        .status_flags = lpr_control_status_flags_from_linux(flags),
        .rights = lpr_backend_rights(ops_id, flags),
        .offset = offset, .backend_state = state, .backend_state_bytes = bytes,
    };
    const int fd = lpr_fd_alloc_initialized(&install);
    if (fd < 0) (void)lpr_backend_state_free(state, bytes);
    return fd;
}

int lpr_control_install_fd(
    uint64_t fd,
    uint8_t ops_id,
    uint64_t linux_flags,
    uint64_t backend_id,
    uint64_t offset)
{
    const uint64_t state_bytes = lpr_backend_state_bytes_for_ops(ops_id);
    if (fd > LPR_LINUX_FD_MAX || state_bytes == 0) {
        return lpr_fd_emfile_result("fd-install-invalid", lpr_fd_table_capacity);
    }
    const int ensure_status = lpr_fd_table_ensure_fd(fd);
    if (ensure_status != 0) {
        return ensure_status;
    }
    uint16_t existing_flags = 0;
    if (lpr_fd_table_get_fd_flags(&lpr_control_fd_table, (uint32_t)fd, &existing_flags) == 0) {
        lpr_browser_diag("install-occupied", fd, ops_id, existing_flags);
        return lpr_fd_emfile_result("fd-install-occupied", lpr_fd_table_capacity);
    }
    void *state = lpr_backend_state_alloc(state_bytes);
    if (state == 0) {
        return -LPR_LINUX_ENOMEM;
    }
    switch (ops_id) {
    case LPR_FD_OPS_FILED: {
        lpr_filed_backend_t *backend = (lpr_filed_backend_t *)state;
        backend->active = 1;
        backend->flags = (uint32_t)linux_flags;
        backend->handle = backend_id;
        backend->lease_fd.raw = -1;
        break;
    }
    case LPR_FD_OPS_DEVICE: {
        lpr_device_backend_t *backend = (lpr_device_backend_t *)state;
        backend->active = 1;
        backend->major = (uint8_t)(backend_id >> 32u);
        backend->minor = (uint8_t)backend_id;
        backend->flags = (uint32_t)linux_flags;
        backend->description_fd.raw = -1;
        break;
    }
    case LPR_FD_OPS_TTY: {
        lpr_tty_backend_t *backend = (lpr_tty_backend_t *)state;
        backend->active = 1;
        backend->flags = (uint32_t)linux_flags;
        backend->handle = backend_id;
        backend->wait_fd.raw = -1;
        backend->lease_fd.raw = -1;
        break;
    }
    case LPR_FD_OPS_DRM: {
        lpr_drm_backend_t *backend = (lpr_drm_backend_t *)state;
        backend->active = 1;
        backend->flags = (uint32_t)linux_flags;
        backend->handle = backend_id;
        backend->wait_fd.raw = -1;
        backend->lease_fd.raw = -1;
        break;
    }
    case LPR_FD_OPS_INPUT: {
        lpr_input_backend_t *backend = (lpr_input_backend_t *)state;
        backend->active = 1;
        backend->flags = (uint32_t)linux_flags;
        backend->handle = backend_id;
        backend->wait_fd.raw = -1;
        backend->lease_fd.raw = -1;
        backend->ring_fd.raw = -1;
        break;
    }
    case LPR_FD_OPS_DMABUF: {
        lpr_dmabuf_backend_t *backend = (lpr_dmabuf_backend_t *)state;
        backend->active = 1;
        backend->writable =
            (linux_flags & LPR_LINUX_O_ACCMODE) == LPR_LINUX_O_RDWR ? 1u : 0u;
        backend->flags = (uint32_t)linux_flags;
        backend->token = backend_id;
        backend->size = offset;
        backend->native.raw = -1;
        backend->lease_fd.raw = -1;
        break;
    }
    case LPR_FD_OPS_SYNC_FILE: {
        lpr_sync_file_backend_t *backend = (lpr_sync_file_backend_t *)state;
        backend->active = 1;
        backend->flags = (uint32_t)linux_flags;
        backend->wait_fd.raw = -1;
        break;
    }
    case LPR_FD_OPS_PIPE: {
        lpr_pipe_backend_t *backend = (lpr_pipe_backend_t *)state;
        backend->active = 1;
        backend->flags = (uint32_t)linux_flags;
        backend->native.raw = (pacha_fd_t)backend_id;
        break;
    }
    case LPR_FD_OPS_EVENT: {
        lpr_event_backend_t *backend = (lpr_event_backend_t *)state;
        backend->active = 1;
        backend->flags = (uint32_t)linux_flags;
        backend->counter = offset;
        backend->wait_fd.raw = -1;
        backend->notify_fd.raw = -1;
        break;
    }
    case LPR_FD_OPS_SOCKET: {
        lpr_socket_backend_t *backend = (lpr_socket_backend_t *)state;
        backend->active = 1;
        backend->flags = (uint32_t)linux_flags;
        backend->handle = backend_id;
        backend->wait_fd.raw = -1;
        backend->lease_fd.raw = -1;
        break;
    }
    case LPR_FD_OPS_EPOLL: {
        lpr_epoll_backend_t *backend = (lpr_epoll_backend_t *)state;
        backend->active = 1;
        backend->flags = (uint32_t)linux_flags;
        backend->instance = backend_id;
        backend->map_bytes = offset;
        backend->wait_fd.raw = -1;
        backend->notify_fd.raw = -1;
        break;
    }
    default:
        (void)lpr_backend_state_free(state, state_bytes);
        return -LPR_LINUX_EINVAL;
    }
    const lpr_fd_install_t install = {
        .ops_id = ops_id,
        .fd_flags = lpr_control_fd_flags_from_linux(linux_flags),
        .access_mode = (uint16_t)(linux_flags & LPR_LINUX_O_ACCMODE),
        .status_flags = lpr_control_status_flags_from_linux(linux_flags),
        .rights = lpr_backend_rights(ops_id, linux_flags),
        .offset = offset,
        .backend_state = state,
        .backend_state_bytes = state_bytes,
    };
    if (lpr_fd_table_install_at(&lpr_control_fd_table, (uint32_t)fd, &install) != 0) {
        lpr_browser_diag("install-race", fd, ops_id, lpr_fd_table_capacity);
        (void)lpr_backend_state_free(state, state_bytes);
        return lpr_fd_emfile_result("fd-install-race", lpr_fd_table_capacity);
    }
    return 0;
}

int64_t lpr_control_close_fd_status(uint64_t fd)
{
    lpr_fd_pin_t pin;
    if (fd > LPR_LINUX_FD_MAX || lpr_fd_table_pin(
            &lpr_control_fd_table, (uint32_t)fd, &pin) != 0)
        return -LPR_LINUX_EBADF;
    lpr_epoll_before_close(fd);
    const int64_t binding_status = pin.ops_id == LPR_FD_OPS_FILED ?
        lpr_filed_endpoint_ready() : 0;
    lpr_fd_drop_t drop;
    const int closed = lpr_fd_table_close_pinned(&lpr_control_fd_table, &pin, &drop);
    const int64_t lock_status=(!closed && !binding_status) ?
        lpr_filed_close_posix_locks(&pin) : 0;
    if (binding_status && pin.ops_id == LPR_FD_OPS_FILED) {
        lpr_fd_table_lock(&lpr_control_fd_table);
        lpr_ofd_t *ofd = &lpr_control_fd_table.ofds[pin.ofd_index];
        if (ofd->active && ofd->generation == pin.ofd_generation &&
            ofd->closing && !ofd->refcount) {
            /* Other IO pins may defer the final drop. Retire authority now,
             * not only when this unpin happens to be the final one. Live
             * dup aliases keep their state and may bind on later use. */
            ((lpr_filed_backend_t *)pin.state)->handle = 0;
        }
        lpr_fd_table_unlock(&lpr_control_fd_table);
    }
    /* The pin prevents an early drop; release it even on binding failure or
     * concurrent close/reuse. A failed close must still remove the old FD. */
    (void)lpr_fd_table_unpin(&lpr_control_fd_table, &pin, &drop);
    const int64_t drop_status = drop.ready ? lpr_backend_finish_drop(&drop) : 0;
    return binding_status ? binding_status : closed ? -LPR_LINUX_EBADF :
        lock_status ? lock_status : drop_status;
}

void lpr_control_close_fd(uint64_t fd)
{
    lpr_browser_diag("control-close", fd, 0, 0);
    (void)lpr_control_close_fd_status(fd);
}

int lpr_control_fd_active(uint64_t fd)
{
    if (fd >= lpr_fd_table_capacity) {
        return 0;
    }
    uint16_t fd_flags = 0;
    return lpr_fd_table_get_fd_flags(&lpr_control_fd_table, (uint32_t)fd, &fd_flags) == 0;
}

int lpr_control_require_fd(uint64_t fd)
{
    if (fd >= lpr_fd_table_capacity) {
        return -LPR_LINUX_EBADF;
    }
    uint16_t fd_flags = 0;
    if (lpr_fd_table_get_fd_flags(&lpr_control_fd_table, (uint32_t)fd, &fd_flags) == 0) {
        return 0;
    }
    return -LPR_LINUX_EBADF;
}

int lpr_control_dup_fd(uint64_t old_fd, uint64_t new_fd, uint64_t cloexec)
{
    const int64_t prepare_status = lpr_fd_prepare_dup(old_fd);
    if (prepare_status != 0) {
        return (int)prepare_status;
    }
    const uint16_t new_flags = cloexec ? LPR_FD_ENTRY_CLOEXEC : 0;
    return lpr_fd_table_dup_at(&lpr_control_fd_table, (uint32_t)old_fd, (uint32_t)new_fd, new_flags) == 0 ?
        0 :
        -LPR_LINUX_EBADF;
}

void lpr_control_sync_backend_flags(uint64_t fd)
{
    if (fd >= lpr_fd_table_capacity) {
        return;
    }
    uint32_t status_flags = 0;
    if (lpr_fd_table_get_status_flags(&lpr_control_fd_table, (uint32_t)fd, &status_flags) != 0)
    {
        return;
    }
    lpr_fd_pin_t pin;
    if (lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)fd, &pin) != 0) {
        return;
    }
    uint32_t *backend_flags = 0;
    switch (pin.ops_id) {
    case LPR_FD_OPS_CGROUP: backend_flags = &((lpr_cgroup_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_FILED: backend_flags = &((lpr_filed_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_DEVICE: backend_flags = &((lpr_device_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_INSTALL_DISK: backend_flags = &((lpr_block_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_TTY: backend_flags = &((lpr_tty_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_DRM: backend_flags = &((lpr_drm_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_AUDIO: backend_flags = &((lpr_audio_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_INPUT: backend_flags = &((lpr_input_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_DMABUF: backend_flags = &((lpr_dmabuf_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_SYNC_FILE: backend_flags = &((lpr_sync_file_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_EVENT: backend_flags = &((lpr_event_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_PIPE: backend_flags = &((lpr_pipe_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_SOCKET: backend_flags = &((lpr_socket_backend_t *)pin.state)->flags; break;
    case LPR_FD_OPS_UNIX: backend_flags = &((struct lpr_unix_socket *)pin.state)->flags; break;
    case LPR_FD_OPS_EPOLL: backend_flags = &((lpr_epoll_backend_t *)pin.state)->flags; break;
    default: break;
    }
    if (backend_flags != 0) {
        *backend_flags = lpr_control_merge_backend_flags(*backend_flags, 0, status_flags);
    }
    lpr_fd_drop_t drop;
    if (lpr_fd_table_unpin(&lpr_control_fd_table, &pin, &drop) == 0 && drop.ready) {
        (void)lpr_backend_finish_drop(&drop);
    }
}

int lpr_control_set_fd_flags(uint64_t fd, uint64_t flags)
{
    const int ensure_status = lpr_control_require_fd(fd);
    if (ensure_status != 0) {
        return ensure_status;
    }
    if (lpr_fd_table_set_fd_flags(
            &lpr_control_fd_table,
            (uint32_t)fd,
            lpr_control_fd_flags_from_fcntl(flags)) != 0)
    {
        return -LPR_LINUX_EBADF;
    }
    return 0;
}

int lpr_control_set_status_flags(uint64_t fd, uint64_t flags)
{
    const int ensure_status = lpr_control_require_fd(fd);
    if (ensure_status != 0) {
        return ensure_status;
    }
    lpr_fd_pin_t pin;
    if (lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)fd, &pin) != 0) return -LPR_LINUX_EBADF;
    if (pin.ops_id == LPR_FD_OPS_UNIX) {
        uint32_t socket_flags = (uint32_t)flags;
        const int status = lpr_unix_socket_flags(&pin, &socket_flags, 1);
        lpr_fd_unpin(&pin);
        return status;
    }
    if (pin.ops_id == LPR_FD_OPS_DEVICE) {
        lpr_device_backend_t *device = pin.state;
        lpr_fd_table_lock(&lpr_control_fd_table);
        const uint32_t status = lpr_control_status_flags_from_linux(flags);
        device->flags = lpr_control_merge_backend_flags(device->flags, 0, status);
        lpr_device_description_set_flags(device, status);
        lpr_fd_table_unlock(&lpr_control_fd_table);
    }
    lpr_fd_unpin(&pin);
    if (lpr_fd_table_set_status_flags(
            &lpr_control_fd_table,
            (uint32_t)fd,
            lpr_control_status_flags_from_linux(flags)) != 0)
    {
        return -LPR_LINUX_EBADF;
    }
    lpr_control_sync_backend_flags(fd);
    return 0;
}

int64_t lpr_control_get_fd_flags(uint64_t fd)
{
    const int ensure_status = lpr_control_require_fd(fd);
    if (ensure_status != 0) {
        return ensure_status;
    }
    uint16_t fd_flags = 0;
    if (lpr_fd_table_get_fd_flags(&lpr_control_fd_table, (uint32_t)fd, &fd_flags) != 0) {
        return -LPR_LINUX_EBADF;
    }
    return (fd_flags & LPR_FD_ENTRY_CLOEXEC) != 0 ? LPR_LINUX_FD_CLOEXEC : 0;
}

int lpr_control_fd_cloexec(uint64_t fd, int *out_cloexec)
{
    if (out_cloexec == 0) {
        return -LPR_LINUX_EFAULT;
    }
    const int ensure_status = lpr_control_require_fd(fd);
    if (ensure_status != 0) {
        return ensure_status;
    }
    uint16_t fd_flags = 0;
    if (lpr_fd_table_get_fd_flags(&lpr_control_fd_table, (uint32_t)fd, &fd_flags) != 0) {
        return -LPR_LINUX_EBADF;
    }
    *out_cloexec = (fd_flags & LPR_FD_ENTRY_CLOEXEC) != 0;
    return 0;
}

int64_t lpr_control_get_status_flags(uint64_t fd, uint32_t access_mode)
{
    const int ensure_status = lpr_control_require_fd(fd);
    if (ensure_status != 0) {
        return ensure_status;
    }
    lpr_fd_pin_t pin;
    if (lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)fd, &pin) != 0) return -LPR_LINUX_EBADF;
    if (pin.ops_id == LPR_FD_OPS_UNIX) {
        uint32_t socket_flags;
        const int status = lpr_unix_socket_flags(&pin, &socket_flags, 0);
        lpr_fd_unpin(&pin);
        return status ? status : (int64_t)socket_flags;
    }
    if (pin.ops_id == LPR_FD_OPS_DEVICE) {
        const uint32_t status = lpr_device_description_flags(pin.state);
        lpr_fd_unpin(&pin);
        return (int64_t)(access_mode | lpr_control_status_flags_to_linux(status));
    }
    lpr_fd_unpin(&pin);
    uint32_t status_flags = 0;
    if (lpr_fd_table_get_status_flags(&lpr_control_fd_table, (uint32_t)fd, &status_flags) != 0) {
        return -LPR_LINUX_EBADF;
    }
    return (int64_t)(access_mode | lpr_control_status_flags_to_linux(status_flags));
}

uint64_t lpr_filed_control_offset(uint64_t fd)
{
    uint64_t offset = 0;
    if (lpr_control_require_fd(fd) == 0 &&
        lpr_fd_table_get_offset(&lpr_control_fd_table, (uint32_t)fd, &offset) == 0)
    {
        return offset;
    }
    return 0;
}

void lpr_filed_control_set_offset(uint64_t fd, uint64_t offset)
{
    if (fd < lpr_fd_table_capacity) {
        if (lpr_control_require_fd(fd) == 0) {
            (void)lpr_fd_table_set_offset(&lpr_control_fd_table, (uint32_t)fd, offset);
        }
    }
}

void lpr_filed_control_advance_offset(uint64_t fd, uint64_t old_offset, uint64_t amount)
{
    const uint64_t new_offset = old_offset + amount;
    lpr_filed_control_set_offset(fd, new_offset);
}

int lpr_pipe_track_native_fd(
    uint64_t fd,
    uint64_t native_fd,
    const struct pacha_fd_info *info)
{
    if (fd > LPR_LINUX_FD_MAX || info == 0) {
        return lpr_fd_emfile_result("pipe-track-invalid", lpr_fd_table_capacity);
    }
    const int ensure_status = lpr_fd_table_ensure_fd(fd);
    if (ensure_status != 0) {
        return ensure_status;
    }
    const uint32_t flags = lpr_pipe_flags_from_info(info);
    const int control_status = lpr_control_install_fd(
        fd,
        LPR_FD_OPS_PIPE,
        flags,
        native_fd,
        0);
    if (control_status != 0) {
        return control_status;
    }
    lpr_pipe_backend_t *pipe = lpr_pipe_backend(fd);
    if (pipe == 0) {
        lpr_control_close_fd(fd);
        return -LPR_LINUX_EIO;
    }
    pipe->active = 1;
    pipe->readable = (info->rights & PACHA_FD_RIGHT_READ) != 0 ? 1u : 0u;
    pipe->writable = (info->rights & PACHA_FD_RIGHT_WRITE) != 0 ? 1u : 0u;
    pipe->flags = flags;
    pipe->native.raw = (pacha_fd_t)native_fd;
    return 0;
}

int lpr_fd_linux_visible_active(uint64_t fd)
{
    return lpr_control_fd_active(fd);
}

int lpr_fd_alloc(uint64_t handle, uint64_t flags)
{
    lpr_filed_backend_t *filed = lpr_backend_state_alloc(sizeof(*filed));
    if (filed == 0) return -LPR_LINUX_ENOMEM;
    *filed = (lpr_filed_backend_t){
        .active = 1,
        .flags = (uint32_t)flags, .handle = handle, .lease_fd.raw = -1,
    };
    const lpr_fd_install_t install = {
        .ops_id = LPR_FD_OPS_FILED,
        .fd_flags = lpr_control_fd_flags_from_linux(flags),
        .access_mode = (uint16_t)(flags & LPR_LINUX_O_ACCMODE),
        .status_flags = lpr_control_status_flags_from_linux(flags),
        .rights = lpr_backend_rights(LPR_FD_OPS_FILED, flags),
        .backend_state = filed, .backend_state_bytes = sizeof(*filed),
    };
    const int fd = lpr_fd_alloc_initialized(&install);
    if (fd < 0) (void)lpr_backend_state_free(filed, sizeof(*filed));
    return fd;
}

int lpr_fd_slot_alloc(void)
{
    return lpr_fd_slot_alloc_from(3);
}

int lpr_fd_slot_available(uint64_t fd)
{
    lpr_fd_arrays_init();
    return fd < lpr_fd_table_soft_limit(&lpr_control_fd_table) &&
        fd < lpr_fd_table_capacity &&
        !lpr_runtime_reserved_fd(fd) &&
        !lpr_control_fd_active(fd);
}

int lpr_fd_slot_alloc_from(uint64_t min_fd)
{
    if (min_fd > LPR_LINUX_FD_MAX) {
        return -LPR_LINUX_EINVAL;
    }
    lpr_fd_arrays_init();
    uint64_t fd = min_fd;
    for (;;) {
        if (fd >= lpr_fd_table_soft_limit(&lpr_control_fd_table))
            return lpr_fd_emfile_result("fd-alloc-soft-limit", lpr_fd_table_capacity);
        if (fd >= lpr_fd_table_capacity) {
            const int status = lpr_fd_table_ensure_fd(fd);
            if (status != 0) {
                return status == -LPR_LINUX_EINVAL ? lpr_fd_emfile_result("fd-alloc-grow-einval", lpr_fd_table_capacity) : status;
            }
        }
        while (fd < lpr_fd_table_capacity) {
            if (lpr_fd_slot_available(fd)) {
                return (int)fd;
            }
            fd++;
        }
        if (lpr_fd_table_capacity >= lpr_fd_table_soft_limit(&lpr_control_fd_table)) {
            lpr_browser_diag("linux-fd-full", min_fd, fd, lpr_fd_table_capacity);
            return lpr_fd_emfile_result("fd-alloc-table-full", lpr_fd_table_capacity);
        }
    }
}

int lpr_control_set_effective_rights(uint32_t fd, uint32_t rights)
{
    int status = -1;
    lpr_fd_table_lock(&lpr_control_fd_table);
    if (fd < lpr_control_fd_table.entry_count &&
        lpr_control_fd_table.entries[fd].active)
    {
        lpr_control_fd_table.entries[fd].effective_rights = rights;
        status = 0;
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);
    return status;
}

static int lpr_manifest_install_first(
    uint32_t fd,
    const lpr_manifest_entry_t *entry,
    const lpr_manifest_ofd_t *ofd,
    const void *record)
{
    if (entry == 0 || ofd == 0 || record == 0 ||
        ofd->backend_id == 0 || ofd->backend_id >= LPR_FD_OPS_COUNT ||
        ofd->record_bytes != lpr_backend_state_bytes_for_ops((uint8_t)ofd->backend_id) ||
        lpr_fd_table_ensure_fd(fd) != 0 || !lpr_fd_slot_available(fd))
    {
        return 0;
    }
    void *state = lpr_backend_state_alloc(ofd->record_bytes);
    if (state == 0) return 0;
    lpr_memcpy(state, record, ofd->record_bytes);
    if (ofd->backend_id == LPR_FD_OPS_CGROUP)
        ((lpr_cgroup_backend_t *)state)->description_map = 0;
    if (ofd->backend_id == LPR_FD_OPS_DEVICE) {
        lpr_device_backend_t *device = state;
        /* A manifest belongs to the old address space, not this mapping. */
        device->description_map = 0;
        if (device->description_fd.raw >= 16 && lpr_device_description_map(device)) {
            (void)lpr_backend_state_free(state, ofd->record_bytes);
            return 0;
        }
    }
    if (ofd->backend_id == LPR_FD_OPS_EVENT &&
        ((lpr_event_backend_t *)state)->subtype == LPR_EVENT_BACKEND_EVENTFD)
    {
        lpr_event_backend_t *event = state;
        event->counter_map = 0;
        if (lpr_event_counter_map(event)) {
            (void)lpr_backend_state_free(state, ofd->record_bytes);
            return 0;
        }
    }
    const lpr_fd_install_t install = {
        .ops_id = (uint8_t)ofd->backend_id,
        .fd_flags = entry->fd_flags,
        .access_mode = ofd->access_mode,
        .status_flags = ofd->status_flags,
        .rights = ofd->rights_ceiling,
        .offset = ofd->offset,
        .backend_state = state,
        .backend_state_bytes = ofd->record_bytes,
    };
    if (lpr_fd_table_install_at(&lpr_control_fd_table, fd, &install) != 0) {
        /* The manifest still owns its capability on installation failure;
         * discard only the speculative mapping in this address space. */
        if (ofd->backend_id == LPR_FD_OPS_DEVICE)
            (void)lpr_device_description_unmap(state);
        if (ofd->backend_id == LPR_FD_OPS_EVENT &&
            ((lpr_event_backend_t *)state)->subtype == LPR_EVENT_BACKEND_EVENTFD)
            (void)lpr_event_counter_unmap(state);
        (void)lpr_backend_state_free(state, ofd->record_bytes);
        return 0;
    }
    return lpr_control_set_effective_rights(fd, (uint32_t)entry->effective_rights) == 0;
}

int lpr_install_manifest_fds(const lpr_manifest_t *manifest)
{
    if (lpr_manifest_fds_installed) return 1;
    lpr_manifest_fds_installed = 1;
    if (manifest == 0) return 0;
    const lpr_manifest_entry_t *entries =
        (const lpr_manifest_entry_t *)((const uint8_t *)manifest + manifest->entry_offset);
    const lpr_manifest_ofd_t *ofds =
        (const lpr_manifest_ofd_t *)((const uint8_t *)manifest + manifest->ofd_offset);
    const lpr_manifest_capability_t *capabilities =
        (const lpr_manifest_capability_t *)((const uint8_t *)manifest + manifest->capability_offset);
    const uint8_t *records = (const uint8_t *)manifest + manifest->record_offset;
    for (uint64_t i = 0; i < manifest->capability_count; ++i) {
        struct pacha_fd_info info;
        if (capabilities[i].ordinal != i ||
            capabilities[i].native_fd < 16 ||
            capabilities[i].native_fd >= PACHAOS_THREAD_SELF_FD ||
            !lpr_native_fd_info(capabilities[i].native_fd, &info) ||
            (info.rights & capabilities[i].rights) != capabilities[i].rights)
        {
            return 0;
        }
    }
    for (uint64_t oi = 0; oi < manifest->ofd_count; ++oi) {
        const lpr_manifest_entry_t *first = 0;
        for (uint64_t ei = 0; ei < manifest->entry_count; ++ei) {
            if (entries[ei].ofd_index == oi) {
                first = &entries[ei];
                break;
            }
        }
        if (first == 0 || first->fd > LPR_LINUX_FD_MAX ||
            lpr_runtime_reserved_fd(first->fd) ||
            !lpr_manifest_install_first(first->fd, first, &ofds[oi],
                records + ofds[oi].record_offset))
        {
            goto rollback;
        }
        for (uint64_t ei = 0; ei < manifest->entry_count; ++ei) {
            const lpr_manifest_entry_t *entry = &entries[ei];
            if (entry == first || entry->ofd_index != oi) continue;
            if (entry->fd > LPR_LINUX_FD_MAX || lpr_runtime_reserved_fd(entry->fd) ||
                lpr_fd_table_ensure_fd(entry->fd) != 0 ||
                lpr_fd_table_dup_at(&lpr_control_fd_table, first->fd, entry->fd,
                    entry->fd_flags) != 0 ||
                lpr_control_set_effective_rights(
                    entry->fd, (uint32_t)entry->effective_rights) != 0)
            {
                goto rollback;
            }
        }
    }
    return 1;

rollback:
    for (uint64_t ei = 0; ei < manifest->entry_count; ++ei)
        if (entries[ei].fd <= LPR_LINUX_FD_MAX &&
            lpr_control_fd_active(entries[ei].fd))
            lpr_control_close_fd(entries[ei].fd);
    return 0;
}

void lpr_state_dump(const char *reason)
{
    lpr_fd_arrays_init();
    lpr_fd_table_lock(&lpr_control_fd_table);
    const uint64_t reason_id = reason != 0 ? pacha_trace_name_id(reason) : 0;
    uint64_t open_count = 0;
    uint64_t live_object_count = 0;
    for (uint64_t fd = 0; fd < lpr_fd_table_capacity; fd += 1) {
        open_count += lpr_control_fd_table.entries[fd].active ? 1u : 0u;
        live_object_count += lpr_control_fd_table.ofds[fd].active ? 1u : 0u;
    }
    uint64_t crc = lpr_control_fd_table.generation ^ open_count;
    pacha_trace6(
        PACHA_TRACE_COMPONENT_LPR,
        PACHA_TRACE_EVENT_LPR_PROCESS,
        PACHA_TRACE_CLASS_ERROR,
        pacha_trace_name_id("lpr.state.begin"),
        (uint64_t)(uint32_t)lpr_linux_current_pid,
        lpr_control_fd_table.generation,
        lpr_fd_table_capacity,
        open_count,
        reason_id);
    pacha_trace6(
        PACHA_TRACE_COMPONENT_LPR,
        PACHA_TRACE_EVENT_LPR_PROCESS,
        PACHA_TRACE_CLASS_ERROR,
        pacha_trace_name_id("lpr.state.counts"),
        (uint64_t)(uint32_t)lpr_linux_current_pid,
        lpr_control_fd_table.generation,
        open_count,
        live_object_count,
        reason_id);
    for (uint64_t fd = 0; fd < lpr_fd_table_capacity; fd += 1) {
        const lpr_fd_entry_t *slot = &lpr_control_fd_table.entries[fd];
        if (!slot->active || slot->ofd_index >= lpr_control_fd_table.ofd_count) {
            continue;
        }
        const lpr_ofd_t *object = &lpr_control_fd_table.ofds[slot->ofd_index];
        if (!object->active) {
            continue;
        }
        crc ^= (fd << 32u) ^ lpr_ofd_ops_id(object) ^ object->refcount ^ object->backend.index;
        pacha_trace6(
            PACHA_TRACE_COMPONENT_LPR,
            PACHA_TRACE_EVENT_LPR_PROCESS,
            PACHA_TRACE_CLASS_ERROR,
            pacha_trace_name_id("lpr.fd.entry"),
            fd,
            lpr_ofd_ops_id(object),
            slot->fd_flags,
            object->status_flags,
            object->refcount);
        switch (lpr_ofd_ops_id(object)) {
        case LPR_FD_OPS_FILED:
            pacha_trace6(
                PACHA_TRACE_COMPONENT_LPR,
                PACHA_TRACE_EVENT_LPR_PROCESS,
                PACHA_TRACE_CLASS_ERROR,
                pacha_trace_name_id("lpr.fd.filed"),
                fd,
                ((lpr_filed_backend_t *)lpr_backend_state_from_ofd(object))->handle,
                object->offset,
                0,
                ((lpr_filed_backend_t *)lpr_backend_state_from_ofd(object))->flags);
            break;
        case LPR_FD_OPS_PIPE:
            pacha_trace6(
                PACHA_TRACE_COMPONENT_LPR,
                PACHA_TRACE_EVENT_LPR_PROCESS,
                PACHA_TRACE_CLASS_ERROR,
                pacha_trace_name_id("lpr.fd.pipe"),
                fd,
                fd,
                ((lpr_pipe_backend_t *)lpr_backend_state_from_ofd(object))->readable,
                ((lpr_pipe_backend_t *)lpr_backend_state_from_ofd(object))->writable,
                ((lpr_pipe_backend_t *)lpr_backend_state_from_ofd(object))->last_wait_events);
            break;
        case LPR_FD_OPS_EVENT:
            pacha_trace3(
                PACHA_TRACE_COMPONENT_LPR,
                PACHA_TRACE_EVENT_LPR_PROCESS,
                PACHA_TRACE_CLASS_ERROR,
                pacha_trace_name_id("lpr.fd.eventfd"),
                fd,
                ((lpr_event_backend_t *)lpr_backend_state_from_ofd(object))->counter);
            break;
        case LPR_FD_OPS_TTY:
            pacha_trace4(
                PACHA_TRACE_COMPONENT_LPR,
                PACHA_TRACE_EVENT_LPR_PROCESS,
                PACHA_TRACE_CLASS_ERROR,
                pacha_trace_name_id("lpr.fd.tty"),
                fd,
                ((lpr_tty_backend_t *)lpr_backend_state_from_ofd(object))->handle,
                (uint64_t)(uint32_t)lpr_linux_current_pgrp);
            break;
        case LPR_FD_OPS_DRM:
            pacha_trace4(
                PACHA_TRACE_COMPONENT_LPR,
                PACHA_TRACE_EVENT_LPR_PROCESS,
                PACHA_TRACE_CLASS_ERROR,
                pacha_trace_name_id("lpr.fd.drm"),
                fd,
                ((lpr_drm_backend_t *)lpr_backend_state_from_ofd(object))->handle,
                ((lpr_drm_backend_t *)lpr_backend_state_from_ofd(object))->flags);
            break;
        case LPR_FD_OPS_INPUT:
            pacha_trace4(
                PACHA_TRACE_COMPONENT_LPR,
                PACHA_TRACE_EVENT_LPR_PROCESS,
                PACHA_TRACE_CLASS_ERROR,
                pacha_trace_name_id("lpr.fd.input"),
                fd,
                ((lpr_input_backend_t *)lpr_backend_state_from_ofd(object))->handle,
                ((lpr_input_backend_t *)lpr_backend_state_from_ofd(object))->flags);
            break;
        case LPR_FD_OPS_SOCKET:
            pacha_trace6(
                PACHA_TRACE_COMPONENT_LPR,
                PACHA_TRACE_EVENT_LPR_PROCESS,
                PACHA_TRACE_CLASS_ERROR,
                pacha_trace_name_id("lpr.fd.socket"),
                fd,
                ((lpr_socket_backend_t *)lpr_backend_state_from_ofd(object))->handle,
                ((lpr_socket_backend_t *)lpr_backend_state_from_ofd(object))->connected,
                ((lpr_socket_backend_t *)lpr_backend_state_from_ofd(object))->connecting,
                (uint64_t)(uint32_t)((lpr_socket_backend_t *)lpr_backend_state_from_ofd(object))->last_error);
            break;
        case LPR_FD_OPS_EPOLL:
            pacha_trace4(
                PACHA_TRACE_COMPONENT_LPR,
                PACHA_TRACE_EVENT_LPR_PROCESS,
                PACHA_TRACE_CLASS_ERROR,
                pacha_trace_name_id("lpr.fd.epoll"),
                fd,
                ((lpr_epoll_backend_t *)lpr_backend_state_from_ofd(object))->instance,
                ((lpr_epoll_backend_t *)lpr_backend_state_from_ofd(object))->map_bytes);
            break;
        default:
            break;
        }
    }
    pacha_trace3(
        PACHA_TRACE_COMPONENT_LPR,
        PACHA_TRACE_EVENT_LPR_PROCESS,
        PACHA_TRACE_CLASS_ERROR,
        pacha_trace_name_id("lpr.state.end"),
        lpr_control_fd_table.generation,
        crc);
    lpr_fd_table_unlock(&lpr_control_fd_table);
}
