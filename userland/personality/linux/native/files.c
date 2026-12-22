#define _GNU_SOURCE
#include "virtual.h"
#include "../../../lpr_supervisor/include/lpr_supervisor/unix.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Linuxの番号空間には明示的に公開したファイルだけを入れる。
 * 標準ストリームはLPR自身の診断も使うので、Task終了まで借用する。 */
struct slot {
    int fd, flags, child;
    struct description *stream;
    char *name;
    uint64_t ofd;
};

/* 比較専用。fork で継承した番号は保持し、子の新規 open は子 PID で区別する。 */
static uint64_t new_ofd(void)
{
    static uint32_t sequence;
    return (uint64_t)process_id() << 32 | ++sequence;
}
static struct slot *table;
static size_t count;

/* ゲストの番号表とは別に、IPC の受信や一時的な購読にも native FD が要る。 */
int reserve_handles(unsigned needed)
{
    struct pacha_table_info table;
    if (pacha_sys_fd_table((struct pacha_value){0}, &table)) return -EMFILE;
    if (table.free >= needed) return 0;
    uint64_t next = (uint64_t)table.capacity * 2;
    if (next < table.capacity + (uint64_t)needed) next = table.capacity + (uint64_t)needed;
    if (pacha_sys_fd_table((struct pacha_value){next}, &table)) return -EMFILE;
    return table.free >= needed ? 0 : -EMFILE;
}

static int grow(unsigned index)
{
    if (index >= 1u << 20) return -EMFILE;
    if (index < count) return 0;
    size_t n = count ? count : 16;
    while (index >= n) n *= 2;
    struct slot *next = realloc(table, n * sizeof *table);
    if (!next) return -ENOMEM;
    for (size_t i = count; i < n; ++i)
        next[i] = (struct slot){i < 3 ? (int)i : -1, 0, -1, NULL, NULL, i < 3 ? new_ofd() : 0};
    table = next;
    count = n;
    return 0;
}

int native_file(int index)
{
    return (unsigned long)index < count ? table[index].fd : -1;
}

struct description *description_for(int index)
{
    return (unsigned)index < count ? table[index].stream : NULL;
}

uint64_t file_identity(int fd)
{
    return (unsigned)fd < count ? table[fd].ofd : 0;
}

void inherit_identity(int fd, uint64_t id)
{
    if (id) table[fd].ofd = id;
}

static int available(unsigned first)
{
    unsigned end = nofile_limit();
    for (size_t i = first; i < count && i < end; ++i)
        if (table[i].fd < 0 && !table[i].stream) return i;
    if (first < count) first = count;
    if (first >= end) return -EMFILE;
    int rc = grow(first);
    return rc ? rc : (int)first;
}

int install_file(int native, int flags)
{
    int fd = available(0);
    if (fd < 0) {
        __pachaos_native_syscall(SYS_close, native, 0, 0, 0, 0, 0);
        return fd;
    }
    table[fd] = (struct slot){native, flags & O_CLOEXEC ? FD_CLOEXEC : 0, -1, NULL, NULL, new_ofd()};
    return fd;
}

/* SCM_RIGHTS でも fork と同じ記述を共有できるように、転送可能な種類では
 * 状態ページの Memory FD を最後の close まで保持する。 */
static struct shared_state *new_state(struct description *s, enum kind kind)
{
    s->state_fd = -1;
    if (kind == FIFO || kind == QUEUE || kind == NOTIFY)
        return mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (reserve_handles(1)) return MAP_FAILED;
    unsigned rights = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER;
    struct pacha_alloc alloc = {{-1, 0, rights}, 4096};
    int fd = pacha_sys_memory_create(alloc);
    if (fd < 0) return MAP_FAILED;
    void *p = unix_map(fd, 4096);
    if (!p) { pacha_sys_fd_close(fd); return MAP_FAILED; }
    s->state_fd = fd;
    return p;
}

/* 失敗時も渡されたハンドルの所有権を引き取る。 */
int install_stream(enum kind kind, int handle, int flags)
{
    return import_stream(kind, handle, flags, -1);
}

int import_stream(enum kind kind, int handle, int flags, int state_fd)
{
    int index = available(0);
    if (index >= 0) {
        struct description *s = calloc(1, sizeof *s);
        if (s) {
            s->state_fd = state_fd;
            s->state = state_fd < 0 ? new_state(s, kind) : unix_map(state_fd, 4096);
            if (s->state && s->state != MAP_FAILED) {
                s->kind = kind;
                s->handle = handle;
                s->refs = 1;
                if (state_fd < 0) s->state->flags = flags & ~O_CLOEXEC;
                table[index] = (struct slot){-1, flags & O_CLOEXEC ? FD_CLOEXEC : 0, -1, s, NULL, new_ofd()};
                return index;
            }
            free(s);
        }
        index = -ENOMEM;
    }
    if (state_fd >= 0) pacha_sys_fd_close(state_fd);
    if (handle >= 0) pacha_sys_fd_close(handle);
    return index;
}

void release_stream(struct description *s)
{
    if (s && !--s->refs) {
        forget_stream(s);
        if (s->monitor) monitor_close(s);
        virtual_close(s->file);
        if (s->kind == LOCAL_SOCKET) unix_close(s->token);
        if (s->state_fd >= 0) pacha_sys_fd_close(s->state_fd);
        if (s->kind == FIFO) {
            if (s->writer >= 0) pacha_sys_fd_close(s->writer);
            job_call(LPRS_FIFO_CLOSE, s->token, 0);
        }
        if (s->handle >= 0) pacha_sys_fd_close(s->handle);
        munmap(s->state, 4096);
        free(s);
    }
}

static long drop(int index)
{
    int fd = table[index].fd;
    struct description *s = table[index].stream;
    free(table[index].name);
    table[index] = (struct slot){.fd = -1, .child = -1};
    release_stream(s);
    if (fd < 3) return 0;
    return __pachaos_native_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
}

static int duplicate(int source, int target, int flags)
{
    int fd = native_file(source);
    struct description *s = description_for(source);
    if (fd < 0 && !s) return -EBADF;
    if (target < 0) return target;
    if (fd >= 3) {
        fd = __pachaos_native_syscall(SYS_dup, fd, 0, 0, 0, 0, 0);
        if (fd < 0) return fd;
    }
    char *name = table[source].name ? strdup(table[source].name) : NULL;
    if (s) ++s->refs;
    drop(target);
    table[target] = (struct slot){fd, flags, -1, s, name, table[source].ofd};
    return target;
}

void files_exec(void)
{
    for (size_t i = 0; i < count; ++i)
        if (table[i].flags & FD_CLOEXEC) drop(i);
}

/* cloneで複製された端点の片方を手放す際、FILE_CLOSEを送ると相手の
 * 接続も閉じてしまう。各側が専有する端点だけを残し、余分な参照を外す。 */
void files_split(int child)
{
    if (child) unix_after_fork();
    for (size_t i = 0; i < count; ++i) {
        struct slot *s = &table[i];
        if (child && s->stream && s->stream->kind == QUEUE) epoll_fork(s->stream);
        if (s->child < 0) continue;
        __pacha_files_detach(child ? s->fd : s->child);
        if (child) s->fd = s->child;
        s->child = -1;
    }
}

int files_prepare(void)
{
    __pacha_files_disconnect();
    unsigned needed = 4;
    for (size_t i = 0; i < count; ++i)
        if (table[i].fd >= 3) ++needed;
    if (reserve_handles(needed)) return -EMFILE;
    for (size_t i = 0; i < count; ++i) {
        struct slot *s = &table[i];
        if (s->fd < 3) continue;
        s->child = __pachaos_native_syscall(SYS_dup, s->fd, 0, 0, 0, 0, 0);
        if (s->child < 0) {
            files_split(0);
            return -EMFILE;
        }
    }
    return 0;
}

static long input(registers *r)
{
    for (;;) {
        job_clear();
        long n = __pachaos_native_syscall(r->rax, 0, r->rsi, r->rdx, 0, 0, 0);
        if (n != -EAGAIN) return n;
        if (job_interrupted()) return -EINTR;
        _Alignas(8) struct pacha_watch watches[] = {
            {0, PACHA_READABLE | PACHA_PEER_CLOSED},
            {job_port(), PACHA_READABLE | PACHA_PEER_CLOSED},
        };
        struct pacha_once wait = {{(uintptr_t)watches, 2}, PACHA_FOREVER};
        runtime_unlock();
        int rc = pacha_sys_wait_once(wait);
        runtime_lock();
        if (rc < 0) return -EINTR;
    }
}

static int dirfd(long dir, const char *path)
{
    if (dir == AT_FDCWD || (path && *path == '/')) return AT_FDCWD;
    return native_file(dir);
}

long file_call_linux(registers *r)
{
    int error = grow(2);
    if (error) return error;
    long result;
    if (virtual_path(r, &result)) return result;
    return backing_call(r);
}

long backing_call(registers *r)
{
    int error;
    long result;
    long n = r->rax, a = r->rdi, b = r->rsi, c = r->rdx, d = r->r10, e = r->r8, f = r->r9;
    switch (n) {
    case SYS_kcmp:
        if (a != process_id() || a != b) return -ESRCH;
        if (c) return -EINVAL;
        if (r->r10 >= count || r->r8 >= count || !table[d].ofd || !table[e].ofd) return -EBADF;
        if (table[d].ofd == table[e].ofd) return 0;
        return table[d].ofd < table[e].ofd ? 1 : 2;
    case SYS_close_range: {
        enum { UNSHARE = 2, CLOEXEC = 4 };
        unsigned first = a, last = b, flags = c;
        if (first > last || flags & ~(UNSHARE | CLOEXEC)) return -EINVAL;
        if ((flags & UNSHARE) && !single_thread()) return -EOPNOTSUPP;
        for (size_t i = first; i < count && i <= last; ++i) {
            if (!table[i].stream && table[i].fd < 0) continue;
            if (flags & CLOEXEC) table[i].flags |= FD_CLOEXEC;
            else drop(i);
        }
        return 0;
    }
    case SYS_socket: case SYS_socketpair: return unix_create(r);
    case SYS_readlinkat:
        a = dirfd(a, (void *)b);
        return __pachaos_native_syscall(n, a, b, c, d, 0, 0);
    case SYS_readlink:
    case SYS_mkdir: case SYS_rmdir:
        return __pachaos_native_syscall(n, a, b, c, d, e, f);
    case SYS_memfd_create: return memfd_new((void *)a, b);
    case SYS_mknod: case SYS_mknodat: return fifo_path(r);
    case SYS_open: case SYS_openat: case SYS_stat: case SYS_lstat:
    case SYS_unlink: case SYS_unlinkat: case SYS_newfstatat: {
        if ((n == SYS_open || n == SYS_openat) && reserve_handles(5)) return -EMFILE;
        long rc = unix_path(r);
        if (rc == -ENOENT) rc = fifo_path(r);
        if (rc != -ENOENT) return rc;
        if (n == SYS_stat || n == SYS_lstat)
            return backing_stat(AT_FDCWD, (void *)a, n == SYS_lstat ? AT_SYMLINK_NOFOLLOW : 0, (void *)b);
        if (n == SYS_newfstatat) return backing_stat(dirfd(a, (void *)b), (void *)b, d, (void *)c);
        if (n == SYS_unlink)
            return __pachaos_native_syscall(n, a, b, c, d, e, f);
        break;
    }
    case SYS_pipe: case SYS_pipe2: case SYS_eventfd: case SYS_eventfd2:
    case SYS_signalfd: case SYS_signalfd4: case SYS_timerfd_create:
    case SYS_epoll_create: case SYS_epoll_create1:
        if (reserve_handles(5)) return -EMFILE;
        return stream_create(r);
    case SYS_poll: case SYS_ppoll: case SYS_select: case SYS_pselect6:
    case SYS_epoll_ctl: case SYS_epoll_wait: case SYS_epoll_pwait:
        return multiplex(r);
    }
    if (n == SYS_open || n == SYS_openat) {
        int index = available(0);
        if (index < 0) return index;
        const char *path = (const char *)(n == SYS_open ? a : b);
        if (n == SYS_openat) a = dirfd(a, (void *)b);
        int fd = __pachaos_native_syscall(n, a, b, c, d, e, f);
        if (fd < 0) return fd;
        int flags = (n == SYS_open ? b : c) & O_CLOEXEC ? FD_CLOEXEC : 0;
        char full[4096];
        if (monitor_path(n == SYS_open ? AT_FDCWD : (int)r->rdi, path, full)) path = full;
        table[index] = (struct slot){fd, flags, -1, NULL, strdup(path), new_ofd()};
        return index;
    }
    if (n == SYS_mmap) {
        if (!(d & MAP_ANONYMOUS)) {
            struct description *memory = description_for(e);
            if (memory && memory->file && memory->file->device == DEV_ZERO)
                return guest_mmap(a, b, c, d | MAP_ANONYMOUS, -1, 0, NULL);
            if (memory && memory->kind == MEMFILE) return guest_mmap(a, b, c, d, e, f, memory);
            e = native_file(e);
            if (e < 0) return -EBADF;
        }
        return guest_mmap(a, b, c, d, e, f, NULL);
    }
    if (n == SYS_access) return __pachaos_native_syscall(n, a, b, 0, 0, 0, 0);
    if (n == SYS_faccessat || n == SYS_faccessat2)
        return __pachaos_native_syscall(n, dirfd(a, (void *)b), b, c, d, 0, 0);
    if (n == SYS_mkdirat || n == SYS_unlinkat)
        return __pachaos_native_syscall(n, dirfd(a, (void *)b), b, c, d, e, f);

    a = (int)a;
    int fd = native_file(a);
    struct description *s = description_for(a);
    if (fd < 0 && !s) return -EBADF;
    if (n == SYS_fstat && fd >= 3) return backing_stat(fd, "", AT_EMPTY_PATH, (void *)b);
    if (n == SYS_fadvise64) {
        if (b < 0 || c < 0 || (unsigned long)d > 5) return -EINVAL;
        return fd >= 3 || (s && s->kind == MEMFILE) ? 0 : -ESPIPE;
    }
    if ((!s || s->kind != LOCAL_SOCKET) &&
        ((n >= SYS_connect && n <= SYS_getsockopt) || n == SYS_accept4 ||
         n == SYS_sendmmsg || n == SYS_recvmmsg)) return -ENOTSOCK;
    if (!s && fd < 3 && launch_info()->terminal) {
        if (n == SYS_fcntl && b == F_GETFL) return O_RDWR;
        if (n != SYS_close && n != SYS_dup && n != SYS_dup2 && n != SYS_dup3 && n != SYS_fcntl)
            return terminal_call(r);
    }
    switch (n) {
    case SYS_close: return drop(a);
    case SYS_read: case SYS_readv:
        if (!fd) return input(r);
        break;
    case SYS_dup: return duplicate(a, available(0), 0);
    case SYS_dup2: case SYS_dup3:
        if (n == SYS_dup3 && (c & ~O_CLOEXEC || a == b)) return -EINVAL;
        if (a == b) return a;
        if ((unsigned long)b >= nofile_limit()) return -EBADF;
        error = grow(b);
        if (error) return error;
        return duplicate(a, b, n == SYS_dup3 && c ? FD_CLOEXEC : 0);
    case SYS_fcntl:
        if (b == F_GETFD) return table[a].flags;
        if (b == F_SETFD) {
            table[a].flags = c & FD_CLOEXEC;
            return 0;
        }
        if (b == F_DUPFD || b == F_DUPFD_CLOEXEC) {
            if ((unsigned long)c >= nofile_limit()) return -EINVAL;
            return duplicate(a, available(c), b == F_DUPFD ? 0 : FD_CLOEXEC);
        }
        if (!s && fd < 3 && b == F_GETFL) return fd ? O_WRONLY : O_RDONLY;
        break;
    }
    if (s) {
        /* 待機中に別スレッドが番号を閉じても、開始済みの操作は同じ記述を使う。 */
        ++s->refs;
        if (s->kind == LOCAL_SOCKET) result = unix_call(s, r);
        else if (s->kind == VIRTUAL) result = virtual_io(s, r);
        else if (s->kind == MEMFILE) result = memfd_call(s, r);
        else result = stream_call(s, r);
        release_stream(s);
        return result;
    }
    return __pachaos_native_syscall(n, fd, b, c, d, e, f);
}

void close_stream(int index) { drop(index); }

static void visit_queues(struct description *s, int closing)
{
    if (closing && s->kind == QUEUE) update_queue(s, s, 1);
    for (size_t i = 0; i < count; ++i) {
        struct description *q = table[i].stream;
        if (q && q->kind == QUEUE) update_queue(q, s, closing);
    }
}

void forget_stream(struct description *s) { visit_queues(s, 1); }
void stream_changed(struct description *s)
{
    if (s->kind == FIFO || s->kind == SIGNALS || s->kind == LOCAL_SOCKET) visit_queues(s, 0);
}


int file_limit(void) { return count; }

int file_alias(int fd, int flags)
{
    return duplicate(fd, available(0), flags & O_CLOEXEC ? FD_CLOEXEC : 0);
}

const char *file_name(int fd)
{
    if (table[fd].name) return table[fd].name;
    struct description *s = description_for(fd);
    if (!s) return launch_info()->terminal ? "/dev/tty" : "pipe:[stdio]";
    if (s->file) return s->file->path;
    switch (s->kind) {
    case PIPE_IN: case PIPE_OUT: case FIFO: return "pipe:[anonymous]";
    case NOTIFY: return "anon_inode:inotify";
    case PIDFD: return "anon_inode:[pidfd]";
    case LOCAL_SOCKET: return "socket:[unix]";
    case MEMFILE: return "/memfd:anonymous (deleted)";
    case QUEUE: return "anon_inode:[eventpoll]";
    case COUNTER: return "anon_inode:[eventfd]";
    case TIMER: return "anon_inode:[timerfd]";
    case SIGNALS: return "anon_inode:[signalfd]";
    default: return "anon_inode";
    }
}
