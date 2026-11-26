#include "lpr_filed_internal.h"
#include "lpr_fd/allocate.h"

#define CGROUP_ROOT "/sys/fs/cgroup"
#define CGROUP_ROOT_LEN 14u
#define CGROUP_DEVICE 0xc600u

struct cgroup_description {
    volatile uint32_t lock;
    uint32_t reserved;
    uint64_t offset, seen;
};

/* A description is shared across fork even when each process has one thread.
 * The process-local lpr_state_lock optimization must never skip this lock. */
static void cg_lock(volatile uint32_t *word)
{
    while (__atomic_exchange_n(word, 1u, __ATOMIC_ACQUIRE))
        (void)lpr_pacha_syscall4(PACHA_RUNTIME_SYSCALL_FUTEX_WAIT,
            (uint64_t)(uintptr_t)word, 1, 0, PACHA_WAIT_UNINTERRUPTIBLE);
}
static void cg_unlock(volatile uint32_t *word)
{
    __atomic_store_n(word, 0, __ATOMIC_RELEASE);
    (void)lpr_pacha_syscall2(PACHA_RUNTIME_SYSCALL_FUTEX_WAKE,
        (uint64_t)(uintptr_t)word, 1);
}

static int64_t cg_call(lprs_cgroup_request_t *r)
{
    lpr_linux_process_state_init();
    if (!lpr_supervisor_enabled) return -LPR_LINUX_ENOSYS;
    void *page = 0;
    pacha_fd_t fd = lpr_create_standalone_wire_page(&page);
    if (fd < 16) return fd;
    r->token = lpr_supervisor_token;
    lpr_memcpy(lpr_process_client_payload(page), r, sizeof(*r));
    uint64_t result = 0;
    int64_t status = lpr_process_client_call(&lpr_request_id,
        lpr_pacha_status_to_errno, LPRS_OP_CGROUP, fd, page, sizeof(*r), -1, &result);
    if (!status) lpr_memcpy(r, lpr_process_client_payload(page), sizeof(*r));
    lpr_destroy_standalone_wire_page(fd, page);
    return status;
}

static int64_t cg_map(lpr_cgroup_backend_t *b)
{
    /* Serialize lazy mapping after exec with close/F_SETFL's existing table
     * lock. Pins keep the backend alive while the lock is released for RPC. */
    lpr_fd_table_lock(&lpr_control_fd_table);
    int64_t status = 0;
    if (!b->description_map) {
        int64_t map = lpr_pacha_syscall6(PACHAOS_SYSCALL_MMAP,
            (uint64_t)b->description_fd.raw, 0, 4096,
            PACHAOS_PROT_READ | PACHAOS_PROT_WRITE, PACHAOS_MMAP_SHARED, 0);
        if (map < 4096) status = lpr_pacha_status_to_errno(map);
        else b->description_map = (uint64_t)map;
    }
    lpr_fd_table_unlock(&lpr_control_fd_table);
    return status;
}
int lpr_cgroup_active(uint64_t fd)
{
    lpr_fd_pin_t pin;
    if (fd > LPR_LINUX_FD_MAX || lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)fd, &pin)) return 0;
    int active = pin.ops_id == LPR_FD_OPS_CGROUP;
    lpr_fd_unpin(&pin); return active;
}
static int cg_pin(uint64_t fd, lpr_fd_pin_t *pin)
{
    if (fd > LPR_LINUX_FD_MAX || lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)fd, pin)) return 0;
    if (pin->ops_id == LPR_FD_OPS_CGROUP) return 1;
    lpr_fd_unpin(pin); return 0;
}
static int64_t cg_stat(lprs_cgroup_request_t *r, uint64_t output, int deleted_ok)
{
    if (!output) return -LPR_LINUX_EFAULT;
    r->action = LPRS_CGROUP_STAT;
    int64_t status = cg_call(r);
    int removed = status == -LPR_LINUX_ENODEV && deleted_ok;
    if (status && !removed) return status;
    lpr_linux_stat_t *st = (void *)(uintptr_t)output;
    lpr_memset(st, 0, sizeof(*st));
    st->st_dev = CGROUP_DEVICE;
    st->st_ino = (r->id + 1) * 8 + r->kind;
    st->st_mode = removed ? (r->kind ? LPR_LINUX_S_IFREG | 0444u : LPR_LINUX_S_IFDIR | 0755u) : (uint32_t)r->mode;
    st->st_nlink = removed ? 0 : r->kind ? 1 : 2;
    st->st_blksize = 4096;
    /* Existing inotify scans metadata. A sequence, rather than the sampled
     * populated bit, also detects empty/refilled groups between scans. */
    st->st_mtime_sec = (int64_t)(r->sequence / 1000000000u);
    st->st_mtime_nsec = (int64_t)(r->sequence % 1000000000u);
    return 0;
}

static int64_t cg_open(lprs_cgroup_request_t *r, uint64_t flags)
{
    const uint64_t supported = LPR_LINUX_O_ACCMODE | LPR_LINUX_O_CLOEXEC |
        LPR_LINUX_O_DIRECTORY | LPR_LINUX_O_NOFOLLOW | LPR_LINUX_O_NONBLOCK |
        LPR_LINUX_O_LARGEFILE | LPR_LINUX_O_NOCTTY | LPR_LINUX_O_PATH |
        LPR_LINUX_O_CREAT | LPR_LINUX_O_EXCL | LPR_LINUX_O_TRUNC;
    if (flags & ~supported) return -LPR_LINUX_EINVAL;
    if ((flags & LPR_LINUX_O_ACCMODE) == LPR_LINUX_O_ACCMODE) return -LPR_LINUX_EINVAL;
    if ((flags & (LPR_LINUX_O_CREAT | LPR_LINUX_O_EXCL)) == (LPR_LINUX_O_CREAT | LPR_LINUX_O_EXCL)) return -LPR_LINUX_EEXIST;
    if ((flags & LPR_LINUX_O_DIRECTORY) && r->kind) return -LPR_LINUX_ENOTDIR;
    if (!(flags & LPR_LINUX_O_PATH) && (flags & LPR_LINUX_O_ACCMODE)) {
        if (!r->kind) return -LPR_LINUX_EISDIR;
        if (r->kind != LPRS_CGROUP_PROCS && r->kind != LPRS_CGROUP_SUBTREE_CONTROL) return -LPR_LINUX_EACCES;
        /* Querying credentials here only gates open. LPRS checks the current
         * authenticated credentials again for every mutating operation. */
        if (lpr_linux_geteuid()) return -LPR_LINUX_EACCES;
    }
    uint64_t rights = PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_INSPECT;
    int64_t fd = lpr_pacha_syscall3(PACHAOS_SYSCALL_VMO_CREATE, 4096, rights, 0);
    if (fd < 16) return lpr_pacha_status_to_errno(fd);
    lpr_cgroup_backend_t b = {.active = 1, .kind = (uint8_t)r->kind,
        .flags = (uint32_t)flags, .id = r->id, .description_fd = {(pacha_fd_t)fd}};
    int64_t status = cg_map(&b);
    if (!status) {
        struct cgroup_description *d = (void *)(uintptr_t)b.description_map;
        d->seen = r->sequence;
        status = lpr_fd_alloc_state(LPR_FD_OPS_CGROUP, flags, 0, &b, sizeof(b));
    }
    if (status < 0) (void)lpr_cgroup_close(&b);
    return status;
}

/* Resolve components against LPRS IDs. In particular a stale directory FD
 * cannot become a newly created directory at the same pathname. */
static int64_t cg_resolve(uint64_t dirfd, const char *path, lprs_cgroup_request_t *r,
    const char **last, int parent)
{
    r->kind = LPRS_CGROUP_DIRECTORY;
    const char *tail = path;
    if (path[0] == '/') {
        if (lpr_strncmp(path, CGROUP_ROOT, CGROUP_ROOT_LEN) ||
            (path[CGROUP_ROOT_LEN] && path[CGROUP_ROOT_LEN] != '/')) return 1;
        tail += CGROUP_ROOT_LEN;
    } else {
        lpr_fd_pin_t pin;
        if (!cg_pin(dirfd, &pin)) return 1;
        const lpr_cgroup_backend_t *b = pin.state;
        r->id = b->id; r->kind = b->kind;
        lpr_fd_unpin(&pin);
    }
    size_t path_len = lpr_strnlen(path, LPR_LINUX_PATH_MAX);
    if (path_len == LPR_LINUX_PATH_MAX) return -LPR_LINUX_ENAMETOOLONG;
    r->action = LPRS_CGROUP_STAT;
    int64_t status = cg_call(r);
    if (status) return status;
    while (*tail) {
        while (*tail == '/') ++tail;
        if (!*tail) break;
        const char *start = tail;
        while (*tail && *tail != '/') ++tail;
        size_t n = (size_t)(tail - start);
        const char *next = tail;
        while (*next == '/') ++next;
        if (parent && !*next) { *last = start; return 0; }
        if (n > 255) return -LPR_LINUX_ENAMETOOLONG;
        if (!r->id && n == 2 && start[0] == '.' && start[1] == '.') return -LPR_LINUX_EOPNOTSUPP;
        r->length = n; lpr_memcpy(r->data, start, n);
        r->action = LPRS_CGROUP_LOOKUP;
        status = cg_call(r);
        if (status) return status;
        if (*tail == '/' && r->kind) return -LPR_LINUX_ENOTDIR;
    }
    if (parent) return -LPR_LINUX_EEXIST;
    return 0;
}
int lpr_cgroup_path(uint64_t dirfd, const char *path, uint32_t action,
    uint64_t arg, int64_t *result)
{
    if (!path) return 0;
    lprs_cgroup_request_t r = {0};
    const char *last = NULL;
    int64_t status = cg_resolve(dirfd, path, &r, &last, action == LPR_CGROUP_MKDIR);
    if (status == 1) return 0;
    if (!status) switch (action) {
    case LPR_CGROUP_OPEN: status = cg_open(&r, arg); break;
    case LPR_CGROUP_STAT: status = cg_stat(&r, arg, 0); break;
    case LPR_CGROUP_STATFS: status = lpr_cgroup_statfs(arg); break;
    case LPR_CGROUP_ACCESS:
        if (arg & ~7u) status = -LPR_LINUX_EINVAL;
        else if ((arg & 1u) && r.kind) status = -LPR_LINUX_EACCES;
        else if ((arg & 2u) && (lpr_linux_geteuid() || (r.kind && r.kind != LPRS_CGROUP_PROCS && r.kind != LPRS_CGROUP_SUBTREE_CONTROL))) status = -LPR_LINUX_EACCES;
        break;
    case LPR_CGROUP_MKDIR: {
        size_t n = 0; while (last[n] && last[n] != '/') ++n;
        if (n > 255) { status = -LPR_LINUX_ENAMETOOLONG; break; }
        r.action = LPRS_CGROUP_MKDIR; r.length = n;
        lpr_memcpy(r.data, last, n); status = cg_call(&r); break;
    }
    case LPR_CGROUP_UNLINK:
        if (arg != 0x200u) status = arg ? -LPR_LINUX_EINVAL : -LPR_LINUX_EPERM;
        else { r.action = LPRS_CGROUP_RMDIR; status = cg_call(&r); }
        break;
    default: status = -LPR_LINUX_EINVAL;
    }
    *result = status; return 1;
}

int64_t lpr_cgroup_close(lpr_cgroup_backend_t *b)
{
    if (b->description_map) (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, b->description_map, 4096);
    b->description_map = 0;
    return lpr_close_native_fd_if_open((uint64_t)b->description_fd.raw);
}
int64_t lpr_cgroup_seek(lpr_cgroup_backend_t *b, uint64_t offset, uint64_t whence)
{
    int64_t status = cg_map(b); if (status) return status;
    struct cgroup_description *d = (void *)(uintptr_t)b->description_map;
    cg_lock(&d->lock);
    uint64_t base = whence == 1 ? d->offset : 0;
    if (whence > 1 || base > INT64_MAX || (int64_t)offset < -(int64_t)base ||
        ((int64_t)offset > 0 && base > (uint64_t)INT64_MAX - offset)) status = -LPR_LINUX_EINVAL;
    else { d->offset = base + offset; status = (int64_t)d->offset; }
    cg_unlock(&d->lock); return status;
}
static int64_t cg_rw(lpr_cgroup_backend_t *b, uint64_t buffer, uint64_t count, int write)
{
    if (!buffer && count) return -LPR_LINUX_EFAULT;
    if (!count) return 0;
    if (!b->kind) return -LPR_LINUX_EISDIR;
    int64_t status = cg_map(b); if (status) return status;
    lprs_cgroup_request_t r = {.id = b->id, .kind = b->kind,
        .action = write ? LPRS_CGROUP_WRITE : LPRS_CGROUP_READ};
    if (write && count > sizeof(r.data)) return -LPR_LINUX_E2BIG;
    r.length = count < sizeof(r.data) ? count : sizeof(r.data);
    struct cgroup_description *d = (void *)(uintptr_t)b->description_map;
    cg_lock(&d->lock);
    r.offset = d->offset;
    if (write) lpr_memcpy(r.data, (void *)(uintptr_t)buffer, r.length);
    status = cg_call(&r);
    if (!status) {
        if (!write) lpr_memcpy((void *)(uintptr_t)buffer, r.data, r.length);
        d->offset += r.length;
        if (!write) d->seen = r.sequence;
        status = (int64_t)r.length;
    }
    cg_unlock(&d->lock); return status;
}
int64_t lpr_cgroup_io(const lpr_fd_pin_t *pin, uint64_t buffer, uint64_t count, uint32_t op)
{
    lpr_cgroup_backend_t *b = pin->state;
    if (op < 2) return cg_rw(b, buffer, count, op == 1);
    if (op == 4) return -LPR_LINUX_ENOTTY;
    if (op == 5) { lprs_cgroup_request_t r = {.id = b->id, .kind = b->kind}; return cg_stat(&r, buffer, 1); }
    if (count > 1024 || (!buffer && count)) return -LPR_LINUX_EINVAL;
    const lpr_linux_iovec_t *iov = (void *)(uintptr_t)buffer;
    if (op == 3) {
        uint8_t bytes[sizeof(((lprs_cgroup_request_t *)0)->data)];
        uint64_t n = 0;
        for (uint64_t i = 0; i < count; ++i) {
            if (iov[i].len > sizeof(bytes) - n) return -LPR_LINUX_E2BIG;
            if (!iov[i].base && iov[i].len) return -LPR_LINUX_EFAULT;
            lpr_memcpy(bytes + n, (void *)(uintptr_t)iov[i].base, iov[i].len);
            n += iov[i].len;
        }
        return cg_rw(b, (uint64_t)(uintptr_t)bytes, n, 1);
    }
    uint64_t total = 0;
    for (uint64_t i = 0; i < count; ++i) {
        int64_t n = cg_rw(b, iov[i].base, iov[i].len, op == 3);
        if (n < 0) return total ? (int64_t)total : n;
        total += (uint64_t)n;
        if ((uint64_t)n != iov[i].len) break;
    }
    return (int64_t)total;
}
int64_t lpr_cgroup_getdents(const lpr_fd_pin_t *pin, uint64_t buffer, uint64_t count)
{
    lpr_cgroup_backend_t *b = pin->state;
    if (b->kind) return -LPR_LINUX_ENOTDIR;
    if (!buffer && count) return -LPR_LINUX_EFAULT;
    int64_t status = cg_map(b); if (status) return status;
    struct cgroup_description *d = (void *)(uintptr_t)b->description_map;
    cg_lock(&d->lock);
    uint64_t written = 0;
    while (written < count) {
        lprs_cgroup_request_t r = {.action = LPRS_CGROUP_LIST, .id = b->id,
            .offset = d->offset, .length = 256};
        status = cg_call(&r);
        if (status || !r.length) break;
        uint16_t size = lpr_dirent_reclen(r.length);
        if (size > count - written) { status = -LPR_LINUX_EINVAL; break; }
        uint8_t *out = (uint8_t *)(uintptr_t)buffer + written;
        lpr_memset(out, 0, size);
        uint64_t inode = (b->id + 1) * 8 + r.kind;
        lpr_memcpy(out, &inode, 8); lpr_memcpy(out + 8, &r.offset, 8);
        lpr_memcpy(out + 16, &size, 2); out[18] = r.kind ? 8 : 4;
        lpr_memcpy(out + 19, r.data, r.length + 1);
        written += size; d->offset = r.offset;
    }
    cg_unlock(&d->lock);
    return written ? (int64_t)written : status;
}
int64_t lpr_cgroup_poll(uint64_t fd, uint32_t events)
{
    lpr_fd_pin_t pin; if (!cg_pin(fd, &pin)) return -LPR_LINUX_EBADF;
    lpr_cgroup_backend_t *b = pin.state;
    int64_t status = cg_map(b);
    if (!status) {
        lprs_cgroup_request_t r = {.id = b->id, .kind = b->kind, .action = LPRS_CGROUP_STAT};
        status = cg_call(&r);
        if (status) status = 0x18u; /* POLLERR | POLLHUP */
        else {
            struct cgroup_description *d = (void *)(uintptr_t)b->description_map;
            cg_lock(&d->lock);
            status = events & (0x1u | 0x4u);
            if (b->kind == LPRS_CGROUP_EVENTS && d->seen != r.sequence) status |= (events & 0x2u) | 0x8u;
            cg_unlock(&d->lock);
        }
    }
    lpr_fd_unpin(&pin); return status;
}
int64_t lpr_cgroup_statfs(uint64_t output)
{
    if (!output) return -LPR_LINUX_EFAULT;
    lpr_linux_statfs_t *st = (void *)(uintptr_t)output;
    lpr_memset(st, 0, sizeof(*st));
    st->f_type = 0x63677270u; st->f_bsize = 4096; st->f_namelen = 255;
    st->f_frsize = 4096; st->f_flags = 0x1u << 10; /* ST_RELATIME */
    return 0;
}
int64_t lpr_cgroup_proc(uint64_t pid, uint64_t fd, unsigned *wait_not_ready)
{
    static const char prefix[] = "0::";
    int64_t status = lpr_linux_write(fd, (uint64_t)(uintptr_t)prefix, 3, wait_not_ready);
    if (status < 0) return status;
    uint64_t offset = 0;
    for (;;) {
        lprs_cgroup_request_t r = {.action = LPRS_CGROUP_PATH, .pid = pid, .offset = offset};
        r.length = sizeof(r.data);
        status = cg_call(&r); if (status) return status;
        if (!r.length) break;
        status = lpr_linux_write(fd, (uint64_t)(uintptr_t)r.data, r.length, wait_not_ready);
        if (status < 0) return status;
        offset += r.length;
    }
    const char newline = '\n';
    status = lpr_linux_write(fd, (uint64_t)(uintptr_t)&newline, 1, wait_not_ready);
    return status < 0 ? status : 0;
}
int64_t lpr_cgroup_mount(uint64_t source, uint64_t target, uint64_t type, uint64_t flags, uint64_t data)
{
    (void)source;
    if (!target || !type) return -LPR_LINUX_EFAULT;
    /* capget exposes no CAP_SYS_ADMIN, and FileD delegates no mount
     * authority to Linux clients. Refuse ordinary mounts before filesystem
     * lookup, as Linux does for an unprivileged caller. The cgroup2 branch
     * below only attaches the already delegated supervisor hierarchy. */
    if (lpr_strcmp((const char *)(uintptr_t)type, "cgroup2")) return -LPR_LINUX_EPERM;
    if (lpr_strcmp((const char *)(uintptr_t)target, CGROUP_ROOT)) return -LPR_LINUX_EOPNOTSUPP;
    if ((flags & ~(2u | 4u | 8u | 16u | (1u << 21))) || (data && *(const char *)(uintptr_t)data)) return -LPR_LINUX_EOPNOTSUPP;
    lprs_cgroup_request_t r = {.action = LPRS_CGROUP_MOUNT}; return cg_call(&r);
}
