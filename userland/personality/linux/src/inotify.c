#define _GNU_SOURCE
#include "virtual.h"
#include "unix.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

/* fork 間で共有する領域にはポインタを置かない。キューの空・非空だけを
 * Event に反映し、親子が同時に読んでも通知が残るようにする。 */
struct watch {
    unsigned id, mask;
    uint64_t cgroup_id, sequence;
    char path[4096];
};

struct monitor {
    pthread_mutex_t lock;
    unsigned sequence, bytes;
    uint64_t generation;
    struct watch watches[32];
    unsigned char data[65536];
};
static struct description *monitors;

static void ready(struct description *s, int on)
{
    uint64_t value = 1;
    struct pacha_range range = {(uintptr_t)&value, sizeof value};
    struct pacha_list list = {(uintptr_t)&range, 1};
    if (on) {
        pacha_sys_io_write(s->handle, list);
    } else {
        pacha_sys_io_read(s->handle, list);
    }
}

static void enqueue(struct description *s, int id, unsigned mask, unsigned cookie,
                    const char *name)
{
    struct monitor *m = s->monitor;
    struct inotify_event event = {.wd = id, .mask = mask, .cookie = cookie};
    size_t n = name ? strlen(name) + 1 : 0;
    event.len = (n + 15) & ~15u;
    /* 最後の一件分はオーバーフローの通知に残す。 */
    unsigned used = m->bytes;
    if (used > sizeof m->data) {
        return;
    }
    size_t space = sizeof m->data - used;
    if (space < sizeof event) {
        return;
    }
    if (space < 2 * sizeof event + event.len) {
        event = (struct inotify_event){.wd = -1, .mask = IN_Q_OVERFLOW};
        n = 0;
    }
    unsigned char *out = m->data + used;
    memcpy(out, &event, sizeof event);
    if (n) {
        memset(out + sizeof event, 0, event.len);
        memcpy(out + sizeof event, name, n);
    }
    if (!used) {
        ready(s, 1);
    }
    m->bytes = used + sizeof event + event.len;
}

static void remove_watch(struct description *s, struct watch *w)
{
    enqueue(s, w->id, IN_IGNORED, 0, NULL);
    w->id = 0;
}

static int create_monitor(int flags)
{
    if (flags & ~(IN_CLOEXEC | IN_NONBLOCK)) {
        return -EINVAL;
    }
    if (reserve_handles(3)) {
        return -EMFILE;
    }
    unsigned rights = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER | PACHA_R_INSPECT;
    struct pacha_alloc allocation = {{-1, 0, rights}, monitor_bytes()};
    int memory = pacha_sys_memory_create(allocation);
    if (memory < 0) {
        return -ENOMEM;
    }

    struct monitor *m = unix_map(memory, monitor_bytes());
    if (!m) {
        pacha_sys_fd_close(memory);
        return -ENOMEM;
    }
    struct pacha_event_create event = {.create = {-1, 0,
                                                  PACHA_R_READ | PACHA_R_WRITE | PACHA_R_WAIT |
                                                      PACHA_R_DUP | PACHA_R_TRANSFER |
                                                      PACHA_R_INSPECT},
                                       .mode = PACHA_EVENT_DRAIN};
    int handle = pacha_sys_io_event(event);
    int fd = handle < 0 ? -EMFILE : install_stream(NOTIFY, handle, flags);
    if (fd < 0) {
        munmap(m, monitor_bytes());
        pacha_sys_fd_close(memory);
        return fd;
    }
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&m->lock, &attr);
    pthread_mutexattr_destroy(&attr);
    struct description *s = description_for(fd);
    s->monitor_fd = memory;
    s->monitor = m;
    monitor_link(s);
    return fd;
}

size_t monitor_bytes(void)
{
    return (sizeof(struct monitor) + 4095) & ~(size_t)4095;
}

void monitor_link(struct description *s)
{
    s->next_monitor = monitors;
    monitors = s;
}

void monitor_close(struct description *s)
{
    struct description **link = &monitors;
    while (*link != s) {
        link = &(*link)->next_monitor;
    }
    *link = s->next_monitor;
    munmap(s->monitor, monitor_bytes());
    pacha_sys_fd_close(s->monitor_fd);
}

/* 世代の変化を確認してから、監視している cgroup のみ問い合わせる。
 * パスを引き直すと同名で作り直された cgroup に監視が移ってしまう。 */
static void refresh_cgroups(struct description *s, uint64_t generation)
{
    struct monitor *m = s->monitor;
    if (generation != UINT64_MAX &&
        __atomic_load_n(&m->generation, __ATOMIC_ACQUIRE) == generation) return;
    pthread_mutex_lock(&m->lock);
    bool retry = false;
    for (unsigned i = 0; i < sizeof m->watches / sizeof *m->watches; ++i) {
        struct watch *w = &m->watches[i];
        if (!w->id || !w->cgroup_id) continue;
        uint64_t sequence;
        int rc = cgroup_sequence(w->cgroup_id, &sequence);
        if (rc == -ENODEV) {
            if (w->mask & IN_DELETE_SELF) enqueue(s, w->id, IN_DELETE_SELF, 0, NULL);
            remove_watch(s, w);
        } else if (rc) {
            retry = true;
        } else if (sequence != w->sequence) {
            w->sequence = sequence;
            if (!(w->mask & IN_MODIFY)) continue;
            enqueue(s, w->id, IN_MODIFY, 0, NULL);
            if (w->mask & IN_ONESHOT) remove_watch(s, w);
        }
    }
    if (!retry) __atomic_store_n(&m->generation, generation, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&m->lock);
}

void monitor_cgroups(void)
{
    if (!monitors) return;
    uint64_t generation = cgroup_generation();
    for (struct description *s = monitors; s; s = s->next_monitor)
        refresh_cgroups(s, generation);
}

static int change_watch(struct description *s, int remove, int id, const char *path,
                        unsigned mask, uint64_t group, uint64_t sequence)
{
    struct monitor *m = s->monitor;
    struct watch *slot = NULL;
    for (unsigned i = 0; i < sizeof m->watches / sizeof *slot; ++i) {
        struct watch *w = &m->watches[i];
        if (!w->id) {
            slot = w;
            continue;
        }
        if (remove) {
            if (w->id != (unsigned)id) {
                continue;
            }
            remove_watch(s, w);
            return 0;
        }
        if (w->cgroup_id != group || strncmp(w->path, path, sizeof w->path)) {
            continue;
        }
        if (mask & IN_MASK_CREATE) {
            return -EEXIST;
        }
        w->mask = mask & IN_MASK_ADD ? w->mask | mask : mask;
        return w->id;
    }
    if (remove) {
        return -EINVAL;
    }
    if (!slot) {
        return -ENOSPC;
    }
    strcpy(slot->path, path);
    slot->mask = mask;
    slot->cgroup_id = group;
    slot->sequence = sequence;
    return slot->id = ++m->sequence;
}

long inotify_call(registers *r)
{
    if (r->rax == SYS_inotify_init || r->rax == SYS_inotify_init1) {
        return create_monitor(r->rax == SYS_inotify_init ? 0 : r->rdi);
    }
    struct description *s = description_for(r->rdi);
    if (!s) {
        return native_file(r->rdi) < 0 ? -EBADF : -EINVAL;
    }
    if (!s->monitor) {
        return -EINVAL;
    }
    int remove = r->rax == SYS_inotify_rm_watch;
    char path[4096];
    unsigned mask = r->rdx;
    uint64_t group = 0, sequence = 0;
    refresh_cgroups(s, cgroup_generation());
    if (!remove) {
        if (!(mask & IN_ALL_EVENTS) || ((mask & IN_MASK_CREATE) && (mask & IN_MASK_ADD))) {
            return -EINVAL;
        }
        if (!r->rsi) {
            return -EFAULT;
        }
        if (!*(char *)r->rsi) {
            return -ENOENT;
        }
        int rc = resolve_path(AT_FDCWD, (void *)r->rsi, path);
        if (rc < 0) return rc;
        if (rc > 0) {
            int number = terminal_number(path);
            if (lprs_is_vt(number)) {
                struct terminal_ref tty = {.number = number};
                struct stat st;
                rc = terminal_stat(&tty, &st);
            } else {
                if (!cgroup_path(path)) return -EOPNOTSUPP;
                rc = cgroup_watch(path, &group, &sequence);
            }
            if (rc) return rc;
            if (mask & IN_ONLYDIR) return -ENOTDIR;
        } else {
            struct stat st;
            rc = __pachaos_native_syscall(mask & IN_DONT_FOLLOW ? SYS_lstat : SYS_stat,
                                          (long)path, (long)&st, 0, 0, 0, 0);
            if (rc) return rc;
            if ((mask & IN_ONLYDIR) && !S_ISDIR(st.st_mode)) return -ENOTDIR;
        }
    }
    pthread_mutex_lock(&s->monitor->lock);
    int rc = change_watch(s, remove, r->rsi, path, mask, group, sequence);
    if (group && rc >= 0) __atomic_store_n(&s->monitor->generation, UINT64_MAX, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s->monitor->lock);
    return rc;
}

long monitor_io(struct description *s, registers *r)
{
    struct monitor *m = s->monitor;
    refresh_cgroups(s, cgroup_generation());
    if (r->rax == SYS_ioctl && r->rsi == FIONREAD) {
        if (!r->rdx) {
            return -EFAULT;
        }
        pthread_mutex_lock(&m->lock);
        int bytes = m->bytes;
        pthread_mutex_unlock(&m->lock);
        *(int *)r->rdx = bytes;
        return 0;
    }
    if (r->rax != SYS_read) {
        return -EINVAL;
    }
    if (!r->rsi) {
        return -EFAULT;
    }
    for (;;) {
        pthread_mutex_lock(&m->lock);
        if (m->bytes) {
            break;
        }
        pthread_mutex_unlock(&m->lock);
        if (s->state->flags & O_NONBLOCK) {
            return -EAGAIN;
        }
        int rc = wait_stream(s, 0);
        if (rc) {
            return rc;
        }
    }
    /* キューは別 Task からも書ける。読み取った長さで境界を固定する。 */
    size_t used = m->bytes;
    size_t n = 0;
    while (n < used) {
        struct inotify_event event;
        if (used > sizeof m->data || used - n < sizeof event) {
            pthread_mutex_unlock(&m->lock);
            return -EIO;
        }
        memcpy(&event, m->data + n, sizeof event);
        if (event.len > used - n - sizeof event) {
            pthread_mutex_unlock(&m->lock);
            return -EIO;
        }
        if (n + sizeof event + event.len > r->rdx) {
            break;
        }
        n += sizeof event + event.len;
    }
    memcpy((void *)r->rsi, m->data, n);
    memmove(m->data, m->data + n, used - n);
    m->bytes = used - n;
    if (used == n) {
        ready(s, 0);
    }
    pthread_mutex_unlock(&m->lock);
    stream_changed(s);
    return n ? (long)n : -EINVAL;
}

/* 監視の照合用にだけ絶対パスを作る。実際の openat は元の dirfd で行う。 */
int monitor_path(int dir, const char *name, char out[4096])
{
    if (!name || !*name) {
        return 0;
    }
    char joined[4096];
    if (*name != '/' && dir != AT_FDCWD) {
        if (native_file(dir) < 3) {
            return 0;
        }
        int n = snprintf(joined, sizeof joined, "%s/%s", file_name(dir), name);
        if (n < 0 || n >= 4096) {
            return 0;
        }
        name = joined;
    }
    int rc = resolve_path(AT_FDCWD, name, out);
    return !rc || (rc > 0 && lprs_is_vt(terminal_number(out)));
}

static void emit(const char *path, unsigned mask, unsigned cookie, const char *to)
{
    const char *base = strrchr(path, '/');
    if (!base) {
        return;
    }
    size_t parent = base == path ? 1 : (size_t)(base - path);
    for (struct description *s = monitors; s; s = s->next_monitor) {
        struct monitor *m = s->monitor;
        pthread_mutex_lock(&m->lock);
        for (unsigned i = 0; i < sizeof m->watches / sizeof *m->watches; ++i) {
            struct watch *w = &m->watches[i];
            if (!w->id || w->cgroup_id) {
                continue;
            }
            int self = !strncmp(path, w->path, sizeof w->path);
            if (!self &&
                (strnlen(w->path, sizeof w->path) != parent || memcmp(w->path, path, parent))) {
                continue;
            }
            unsigned type = mask & ~IN_ISDIR;
            if (self) {
                if (type == IN_DELETE) {
                    type = IN_DELETE_SELF;
                }
                if (type == IN_MOVED_FROM) {
                    type = IN_MOVE_SELF;
                    if (to) {
                        strcpy(w->path, to);
                    }
                }
                if (type == IN_MOVED_TO || type == IN_CREATE) {
                    continue;
                }
            }
            if (type & w->mask) {
                enqueue(s, w->id, type | (mask & IN_ISDIR), self ? 0 : cookie,
                        self ? NULL : base + 1);
                if (w->mask & IN_ONESHOT) {
                    remove_watch(s, w);
                }
            }
            if (w->id && type == IN_DELETE_SELF) {
                remove_watch(s, w);
            }
        }
        pthread_mutex_unlock(&m->lock);
    }
}

/* 成功した操作だけを通知する。監視がなければ事前の存在確認も不要。 */
long monitored_call(registers *r, long (*call)(registers *))
{
    if (!monitors) {
        return call(r);
    }
    int dir = AT_FDCWD, target = AT_FDCWD, fd = r->rdi;
    const char *name = (void *)r->rdi, *dest = NULL;
    unsigned mask, flags = 0;
    switch (r->rax) {
    case SYS_openat:
        dir = fd;
        name = (void *)r->rsi;
        flags = r->rdx;
        mask = IN_OPEN;
        break;
    case SYS_open:
        flags = r->rsi;
        mask = IN_OPEN;
        break;
    case SYS_mkdirat:
        dir = fd;
        name = (void *)r->rsi;
        mask = IN_CREATE | IN_ISDIR;
        break;
    case SYS_mkdir:
        mask = IN_CREATE | IN_ISDIR;
        break;
    case SYS_unlinkat:
        dir = fd;
        name = (void *)r->rsi;
        mask = IN_DELETE | (r->rdx & AT_REMOVEDIR ? IN_ISDIR : 0);
        break;
    case SYS_unlink:
        mask = IN_DELETE;
        break;
    case SYS_rmdir:
        mask = IN_DELETE | IN_ISDIR;
        break;
    case SYS_rename:
        dest = (void *)r->rsi;
        mask = IN_MOVED_FROM;
        break;
    case SYS_renameat:
    case SYS_renameat2:
        dir = fd;
        name = (void *)r->rsi;
        target = r->rdx;
        dest = (void *)r->r10;
        mask = IN_MOVED_FROM;
        break;
    case SYS_link:
    case SYS_symlink:
        name = (void *)r->rsi;
        mask = IN_CREATE;
        break;
    case SYS_linkat:
        dir = r->rdx;
        name = (void *)r->r10;
        mask = IN_CREATE;
        break;
    case SYS_symlinkat:
        dir = r->rsi;
        name = (void *)r->rdx;
        mask = IN_CREATE;
        break;
    case SYS_chmod:
    case SYS_chown:
    case SYS_lchown:
        mask = IN_ATTRIB;
        break;
    case SYS_fchmodat:
    case SYS_fchownat:
    case SYS_utimensat:
        dir = fd;
        name = (void *)r->rsi;
        mask = IN_ATTRIB;
        break;
    case SYS_read:
    case SYS_readv:
    case SYS_pread64:
    case SYS_write:
    case SYS_writev:
    case SYS_pwrite64:
    case SYS_fchmod:
    case SYS_fchown:
    case SYS_ftruncate:
    case SYS_close: {
        struct description *s = description_for(fd);
        if (s && s->kind == TERMINAL && lprs_is_vt(s->state->terminal.number)) {
            name = terminal_name(s);
            mask = r->rax == SYS_close ? ((s->state->flags & O_ACCMODE) ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE) :
                   r->rax == SYS_read || r->rax == SYS_readv ? IN_ACCESS : IN_MODIFY;
            break;
        }
        if (native_file(fd) < 3) {
            return call(r);
        }
        name = file_name(fd);
        switch (r->rax) {
        case SYS_read:
        case SYS_readv:
        case SYS_pread64:
            mask = IN_ACCESS;
            break;
        case SYS_fchmod:
        case SYS_fchown:
            mask = IN_ATTRIB;
            break;
        case SYS_close: {
            int mode =
                __pachaos_native_syscall(SYS_fcntl, native_file(fd), F_GETFL, 0, 0, 0, 0);
            mask = mode & O_ACCMODE ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE;
            break;
        }
        default:
            mask = IN_MODIFY;
            break;
        }
        break;
    }
    default:
        return call(r);
    }
    char path[4096], to[4096];
    if (!monitor_path(dir, name, path) || (dest && !monitor_path(target, dest, to))) {
        return call(r);
    }
    struct stat st;
    int created =
        (flags & O_CREAT) &&
        ((flags & O_EXCL) ||
         __pachaos_native_syscall(SYS_lstat, (long)path, (long)&st, 0, 0, 0, 0) == -ENOENT);
    long rc = call(r);
    if (rc < 0) {
        return rc;
    }
    if (!rc && (mask == IN_ACCESS || (mask == IN_MODIFY && r->rax != SYS_ftruncate))) {
        return rc;
    }
    if (created) {
        emit(path, IN_CREATE, 0, NULL);
    }
    if (dest) {
        unsigned cookie = (unsigned)monotonic_ns() | 1u;
        emit(path, IN_MOVED_FROM, cookie, to);
        emit(to, IN_MOVED_TO, cookie, NULL);
    } else {
        emit(path, mask, 0, NULL);
    }
    return rc;
}
