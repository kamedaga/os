#define _GNU_SOURCE
#include "../../../filed/include/filed/client.h"
#include "virtual.h"
#include "unix.h"
#include <fcntl.h>
#include <kobox2/filesystem.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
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
static uint32_t sequence;

static uint64_t new_ofd(void)
{
    return (uint64_t)process_id() << 32 | ++sequence;
}

struct file_table {
    struct file_table *next;
    struct slot *slots;
    size_t count;
    unsigned refs;
};

/* 他の Thread が待機中の記述は、最後の FD を閉じた後も生きている。
 * fork ではこの一時参照を外し、exec では残す接続を FD 表から選び直す。 */
static struct description *descriptions;
static struct description *queues;
static struct file_table initial_files = {.refs = 1};
static struct file_table *tables = &initial_files;
static _Thread_local struct file_table *files = &initial_files;

struct file_table *files_share(void)
{
    ++files->refs;
    return files;
}

void files_enter(struct file_table *shared)
{
    files = shared;
}

/* ゲストの番号表とは別に、IPC の受信や一時的な購読にも native FD が要る。 */
int reserve_handles(unsigned needed)
{
    struct pacha_table_info table;
    if (pacha_sys_fd_table((struct pacha_value){0}, &table)) {
        return -EMFILE;
    }
    if (table.free >= needed) {
        return 0;
    }
    uint64_t next = (uint64_t)table.capacity * 2;
    if (next < table.capacity + (uint64_t)needed) {
        next = table.capacity + (uint64_t)needed;
    }
    if (pacha_sys_fd_table((struct pacha_value){next}, &table)) {
        return -EMFILE;
    }
    return table.free >= needed ? 0 : -EMFILE;
}

static int grow(unsigned index)
{
    if (index >= 1u << 20) {
        return -EMFILE;
    }
    if (index < files->count) {
        return 0;
    }
    size_t n = files->count ? files->count : 16;
    while (index >= n) {
        n *= 2;
    }
    struct slot *next = realloc(files->slots, n * sizeof *files->slots);
    if (!next) {
        return -ENOMEM;
    }
    for (size_t i = files->count; i < n; ++i) {
        next[i] = (struct slot){i < 3 ? (int)i : -1, 0, -1, NULL, NULL, i < 3 ? new_ofd() : 0};
    }
    files->slots = next;
    files->count = n;
    return 0;
}

int file_cloexec(int index)
{
    return (unsigned)index < files->count && (files->slots[index].flags & FD_CLOEXEC);
}

int native_file(int index)
{
    return (unsigned long)index < files->count ? files->slots[index].fd : -1;
}

struct description *description_for(int index)
{
    return (unsigned)index < files->count ? files->slots[index].stream : NULL;
}

uint64_t file_identity(int fd)
{
    return (unsigned)fd < files->count ? files->slots[fd].ofd : 0;
}

void inherit_identity(int fd, uint64_t id)
{
    if (id) {
        files->slots[fd].ofd = id;
    }
}

static int available(unsigned first)
{
    unsigned end = nofile_limit();
    for (size_t i = first; i < files->count && i < end; ++i) {
        if (files->slots[i].fd < 0 && !files->slots[i].stream) {
            return i;
        }
    }
    if (first < files->count) {
        first = files->count;
    }
    if (first >= end) {
        return -EMFILE;
    }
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
    files->slots[fd] =
        (struct slot){native, flags & O_CLOEXEC ? FD_CLOEXEC : 0, -1, NULL, NULL, new_ofd()};
    return fd;
}

/* SCM_RIGHTS でも fork と同じ記述を共有できるように、転送可能な種類では
 * 状態ページの Memory FD を最後の close まで保持する。 */
static struct shared_state *new_state(struct description *s)
{
    s->state_fd = -1;
    if (reserve_handles(1)) {
        return MAP_FAILED;
    }
    unsigned rights = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER | PACHA_R_INSPECT;
    struct pacha_alloc alloc = {{-1, 0, rights}, 4096};
    int fd = pacha_sys_memory_create(alloc);
    if (fd < 0) {
        return MAP_FAILED;
    }
    void *p = unix_map(fd, 4096);
    if (!p) {
        pacha_sys_fd_close(fd);
        return MAP_FAILED;
    }
    s->state_fd = fd;
    return p;
}

static int register_origin(enum kind kind, uint64_t ofd)
{
    int type;
    switch (kind) {
    case PIPE_IN: type = UX_READ; break;
    case PIPE_OUT: type = UX_WRITE; break;
    case DMA_BUF: type = UX_DMA_BUF; break;
    case MEMFILE: type = UX_MEMORY; break;
    case COUNTER: type = UX_EVENT; break;
    case NOTIFY: type = UX_NOTIFY; break;
    case TIMER: type = UX_TIMER; break;
    case SIGNALS: type = UX_SIGNAL; break;
    case TERMINAL: type = UX_TTY; break;
    default: return 0;
    }

    struct unix_request request = {.cmd = U_OPEN_DESCRIPTION, .arg = type, .ofd = ofd};
    int error = unix_exchange(request, NULL, NULL, NULL);
    return error ? error : 1;
}

void unregister_origin(uint64_t ofd)
{
    struct unix_request request = {.cmd = U_CLOSE_DESCRIPTION, .ofd = ofd};
    unix_exchange(request, NULL, NULL, NULL);
}

/* 失敗時も渡されたハンドルの所有権を引き取る。 */
int install_stream(enum kind kind, int handle, int flags)
{
    return import_stream(kind, handle, flags, -1);
}

int import_stream(enum kind kind, int handle, int flags, int state_fd)
{
    return import_stream_at(available(0), kind, handle, flags, state_fd);
}

/* 新規 open の上限は既存 FD には適用しない。exec は元の番号へ直接戻す。 */
int import_stream_at(int index, enum kind kind, int handle, int flags, int state_fd)
{
    int error = index < 0 ? index : -ENOMEM;
    if (index < 0) {
        goto fail;
    }

    struct description *s = calloc(1, sizeof *s);
    if (!s) {
        goto fail;
    }
    s->state_fd = state_fd;
    s->state = state_fd < 0 ? new_state(s) : unix_map(state_fd, 4096);
    if (!s->state || s->state == MAP_FAILED) {
        free(s);
        goto fail;
    }

    uint64_t ofd = new_ofd();
    if (state_fd < 0) {
        int tracked = register_origin(kind, ofd);
        if (tracked < 0) {
            error = tracked;
            munmap(s->state, 4096);
            pacha_sys_fd_close(s->state_fd);
            free(s);
            goto fail;
        }
        if (tracked) {
            s->origin = ofd;
        }
    }
    s->next = descriptions;
    descriptions = s;
    if (kind == QUEUE) {
        s->wake_tx = -1;
        s->wake_rx = -1;
        s->queue_next = queues;
        queues = s;
    }
    s->kind = kind;
    s->handle = handle;
    s->refs = 1;
    if (state_fd < 0) {
        s->state->flags = flags & ~O_CLOEXEC;
    }
    files->slots[index] = (struct slot){
        .fd = -1,
        .flags = flags & O_CLOEXEC ? FD_CLOEXEC : 0,
        .child = -1,
        .stream = s,
        .ofd = ofd,
    };
    return index;

fail:
    if (state_fd >= 0) {
        pacha_sys_fd_close(state_fd);
    }
    if (handle >= 0) {
        pacha_sys_fd_close(handle);
    }
    return error;
}

void release_stream(struct description *s)
{
    if (s && !--s->refs) {
        if (s->origin) {
            unregister_origin(s->origin);
        }
        forget_stream(s);
        struct description **link = &descriptions;
        while (*link != s) {
            link = &(*link)->next;
        }
        *link = s->next;
        if (s->kind == QUEUE) {
            struct description **qlink = &queues;
            while (*qlink != s) {
                qlink = &(*qlink)->queue_next;
            }
            *qlink = s->queue_next;
            if (s->wake_tx >= 0) {
                pacha_sys_fd_close(s->wake_tx);
            }
            if (s->wake_rx >= 0) {
                pacha_sys_fd_close(s->wake_rx);
            }
        }

        if (s->monitor) {
            monitor_close(s);
        }
        if (s->drm) drm_close(s->drm);
        if (s->input) input_close(s);
        virtual_close(s->file);
        if (s->kind == LOCAL_SOCKET) {
            unix_close(s->token);
        }
        if (s->state_fd >= 0) {
            pacha_sys_fd_close(s->state_fd);
        }
        if (s->kind == FIFO) {
            if (s->writer >= 0) {
                pacha_sys_fd_close(s->writer);
            }
            job_call(LPRS_FIFO_CLOSE, s->token, 0);
        }
        if (s->handle >= 0) {
            pacha_sys_fd_close(s->handle);
        }
        munmap(s->state, 4096);
        free(s);
    }
}

static long drop(int index)
{
    int fd = files->slots[index].fd;
    struct description *s = files->slots[index].stream;
    free(files->slots[index].name);
    files->slots[index] = (struct slot){.fd = -1, .child = -1};
    release_stream(s);
    if (fd < 3) {
        return 0;
    }
    return __pachaos_native_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
}

static int duplicate(int source, int target, int flags)
{
    int fd = native_file(source);
    struct description *s = description_for(source);
    if (fd < 0 && !s) {
        return -EBADF;
    }
    if (target < 0) {
        return target;
    }
    if (fd >= 3) {
        fd = __pachaos_native_syscall(SYS_dup, fd, 0, 0, 0, 0, 0);
        if (fd < 0) {
            return fd;
        }
    }
    char *name = files->slots[source].name ? strdup(files->slots[source].name) : NULL;
    if (s) {
        ++s->refs;
    }
    drop(target);
    files->slots[target] = (struct slot){fd, flags, -1, s, name, files->slots[source].ofd};
    return target;
}

void files_leave(struct file_table *shared)
{
    struct file_table *previous = files;
    if (shared) {
        files = shared;
    }
    if (!--files->refs) {
        for (size_t i = 0; i < files->count; ++i) {
            drop(i);
        }
        struct file_table **link = &tables;
        while (*link != files) {
            link = &(*link)->next;
        }
        *link = files->next;
        free(files->slots);
        if (files != &initial_files) {
            free(files);
        }
    }
    files = shared ? previous : NULL;
}

/* FD 番号表だけ分離し、開いたファイルの位置やストリームは共有する。 */
int files_unshare(void)
{
    if (files->refs == 1) {
        return 0;
    }

    struct file_table *old = files;
    struct file_table *copy = calloc(1, sizeof *copy);
    if (!copy) {
        return -ENOMEM;
    }

    copy->next = tables;
    tables = copy;
    copy->refs = 1;
    files = copy;
    int error = grow(old->count ? old->count - 1 : 2);
    for (size_t i = 0; !error && i < old->count; ++i) {
        struct slot slot = old->slots[i];
        if (slot.name) {
            slot.name = strdup(slot.name);
            if (!slot.name) {
                error = -ENOMEM;
                break;
            }
        }

        if (slot.fd >= 3) {
            slot.fd = __pachaos_native_syscall(SYS_dup, slot.fd, 0, 0, 0, 0, 0);
            if (slot.fd < 0) {
                error = slot.fd;
                free(slot.name);
                break;
            }
        }
        if (slot.stream) {
            ++slot.stream->refs;
        }
        copy->slots[i] = slot;
    }

    if (error) {
        files_leave(copy);
        files = old;
        return error;
    }
    --old->refs;
    return 0;
}

int __pacha_files_offer(int, struct file_ticket *);
int __pacha_files_inherit(struct ipc_inbox *, uint64_t, uint64_t);

int pack_exec_files(struct lprs_arguments *args, size_t used)
{
    int error = grow(2);
    if (error) {
        return error;
    }

    args->ofd_sequence = sequence;
    size_t space = sizeof args->strings;
    for (size_t i = 0; i < files->count; ++i) {
        const struct slot *slot = &files->slots[i];
        if (slot->flags & FD_CLOEXEC) {
            continue;
        }

        if (slot->stream) {
            continue;
        }

        if (slot->fd < 0) {
            continue;
        }

        struct lprs_exec_file entry = {
            .index = i,
            .standard = slot->fd < 3 ? slot->fd : -1,
            .ofd = slot->ofd,
        };
        if (space - used < sizeof entry) {
            return -E2BIG;
        }

        if (entry.standard < 0) {
            error = __pacha_files_offer(slot->fd, &entry.ticket);
            if (error) {
                return error;
            }
        }

        space -= sizeof entry;
        memcpy(args->strings + space, &entry, sizeof entry);
        ++args->file_count;
    }

    return stage_descriptions(args);
}

int inherited_index(struct description *source, int end)
{
    for (int i = 0; i < end && (size_t)i < files->count; ++i) {
        if (files->slots[i].stream == source && !(files->slots[i].flags & FD_CLOEXEC)) {
            return i;
        }
    }
    return -1;
}

int stage_descriptions(struct lprs_arguments *args)
{
    for (size_t i = 0; i < files->count; ++i) {
        struct description *s = files->slots[i].stream;
        if (!s) {
            continue;
        }

        if (files->slots[i].flags & FD_CLOEXEC) {
            continue;
        }
        int alias = inherited_index(s, i);
        int error = stage_description(args, s, i, alias);
        if (error) {
            return error;
        }
    }

    /* 別の FD 表にだけ残った接続も旧 Task の終了時に閉じる。 */
    for (struct description *s = descriptions; s; s = s->next) {
        if (!s->origin && s->kind != LOCAL_SOCKET && s->kind != FIFO) {
            continue;
        }
        if (inherited_index(s, files->count) < 0) {
            int error = stage_close(args, s);
            if (error) {
                return error;
            }
        }
    }

    /* 全ての別名を復元した後に監視関係を構築する。 */
    for (size_t i = 0; i < files->count; ++i) {
        struct description *s = files->slots[i].stream;
        if (s && s->kind == QUEUE && inherited_index(s, files->count) == (int)i) {
            int error = stage_interests(args, s, i);
            if (error) {
                return error;
            }
        }
    }

    return 0;
}

static int restore_file(struct ipc_inbox *box)
{
    struct lprs_inherited entry;
    const struct pacha_message *reply = &box->delivery.message;
    if (reply->size != sizeof entry) {
        return -EPROTO;
    }

    memcpy(&entry, reply->data, sizeof entry);
    int error = grow(entry.index);
    if (error) {
        return error;
    }

    if (entry.record != INHERIT_WATCH && entry.record != INHERIT_CLOSE &&
        file_identity(entry.index)) {
        return -EPROTO;
    }

    if (entry.record == INHERIT_ALIAS) {
        if (entry.source < 0 || entry.source >= entry.index || !description_for(entry.source)) {
            return -EPROTO;
        }
        return duplicate(entry.source, entry.index, 0) < 0 ? -EBADF : 0;
    }
    if (entry.record == INHERIT_WATCH) {
        return restore_interest(&entry);
    }
    if (entry.record == INHERIT_CLOSE) {
        if (entry.ofd) {
            unregister_origin(entry.ofd);
        } else if (entry.kind == LOCAL_SOCKET) {
            unix_close(entry.token);
        } else {
            job_call(LPRS_FIFO_CLOSE, entry.token, 0);
        }
        return 0;
    }
    if (entry.record == INHERIT_STREAM) {
        int fd = restore_description(&entry, box);
        if (fd < 0) {
            return fd;
        }
        files->slots[entry.index].ofd = entry.ofd;
        return 0;
    }

    int fd = entry.standard;
    if (fd < 0) {
        fd = __pacha_files_inherit(box, entry.handle, credentials_owner());
        if (fd < 0) {
            return fd;
        }
    }

    drop(entry.index);
    files->slots[entry.index] = (struct slot){.fd = fd, .child = -1, .ofd = entry.ofd};
    return 0;
}

/* PID 1 が初めてユーザーコードを実行する前にだけ呼ぶ。
 * 対象のファイル表と資格情報で受信が完了してから番号を公開する。 */
int accept_capsule_file(const struct lprs_start *start)
{
    unsigned index = start->guest_fd;
    if (index < 3 || index >= nofile_limit() || start->program_size) {
        return -EBADF;
    }
    int error = grow(index);
    if (error) {
        return error;
    }

    struct ipc_inbox box = IPC_INBOX_INIT;
    uint64_t handle;
    error = file_accept(LPRS_FILES, start->ticket, &box, &handle);
    if (!error) {
        int fd = __pacha_files_inherit(&box, handle, credentials_owner());
        if (fd < 0) {
            error = fd;
        } else {
            files->slots[index] = (struct slot){.fd = fd, .child = -1, .ofd = new_ofd()};
        }
    }
    ipc_release(&box);
    return error;
}

int restore_exec_files(const struct lprs_arguments *args)
{
    unsigned total = args->file_count + args->stream_count;
    sequence = args->ofd_sequence;
    int error = grow(2);
    if (error) {
        return error;
    }

    /* 閉じた標準入出力も復元するため、まずゲストの番号表だけを空にする。 */
    for (int i = 0; i < 3; ++i) {
        drop(i);
    }

    struct lprs_request request = {.op = LPRS_TAKE_FILE};
    struct pacha_message message;
    ipc_message(&message, &request, sizeof request);
    struct pacha_receive limit = {sizeof(struct lprs_inherited), PACHA_IPC_FDS, PACHA_FOREVER};

    for (unsigned i = 0; i < total; ++i) {
        if (reserve_handles(PACHA_IPC_FDS)) {
            return -EMFILE;
        }

        struct ipc_inbox box = IPC_INBOX_INIT;
        if (ipc_call(job_port(), &message, limit, &box)) {
            return -EIO;
        }

        error = restore_file(&box);
        ipc_release(&box);
        if (error) {
            return error;
        }
    }

    return 0;
}

void files_exec(void)
{
    for (size_t i = 0; i < files->count; ++i) {
        if (files->slots[i].flags & FD_CLOEXEC) {
            drop(i);
        }
    }
}

/* fork 後は呼出元の表だけを残す。他の Thread が使う FileD の
 * 接続は親に残るため、閉鎖要求を送らずに子の複製だけを外す。 */
void files_after_fork(void)
{
    /* 待機していた親の Thread は子にはいない。各記述に作業用の
     * 参照を一つ持たせ、残る表の参照を数え終えてから外す。 */
    for (struct description *s = descriptions; s; s = s->next) {
        s->refs = 1;
        if (s->kind == QUEUE) {
            epoll_fork(s);
        }
    }
    for (struct file_table *t = tables; t; t = t->next) {
        for (size_t i = 0; i < t->count; ++i) {
            if (t->slots[i].stream) {
                ++t->slots[i].stream->refs;
            }
        }
    }

    struct file_table *table = tables;
    while (table) {
        struct file_table *next = table->next;
        table->refs = 1;
        if (table != files) {
            for (size_t i = 0; i < table->count; ++i) {
                struct slot *slot = &table->slots[i];
                if (slot->fd >= 3) {
                    __pacha_files_detach(slot->fd);
                    slot->fd = -1;
                }
            }
            files_leave(table);
        }
        table = next;
    }

    struct description *s = descriptions;
    while (s) {
        struct description *next = s->next;
        release_stream(s);
        s = next;
    }
}

/* cloneで複製された端点の片方を手放す際、FILE_CLOSEを送ると相手の
 * 接続も閉じてしまう。各側が専有する端点だけを残し、余分な参照を外す。 */
void files_split(int child)
{
    if (child) {
        unix_after_fork();
        network_after_fork();
    }
    for (size_t i = 0; i < files->count; ++i) {
        struct slot *s = &files->slots[i];
        if (s->child < 0) {
            continue;
        }
        __pacha_files_detach(child ? s->fd : s->child);
        if (child) {
            s->fd = s->child;
        }
        s->child = -1;
    }
}

static int inherit_file(int port, int fd)
{
    if (port < 0) return __pachaos_native_syscall(SYS_dup, fd, 0, 0, 0, 0, 0);
    struct file_ticket ticket;
    int rc = __pacha_files_offer(fd, &ticket);
    if (rc) return rc;
    struct ipc_inbox box = IPC_INBOX_INIT;
    uint64_t handle;
    rc = file_inherit(port, ticket, &box, &handle);
    if (!rc) rc = __pacha_files_inherit(&box, handle, credentials_child_owner());
    ipc_release(&box);
    return rc;
}

int files_prepare(int port)
{
    unsigned inherited = 0;
    for (size_t i = 0; i < files->count; ++i) {
        if (files->slots[i].fd >= 3) ++inherited;
    }
    /* ファイルのない連続 fork では、空のキューを毎回複製・解除しない。
     * FD 表に余裕がない場合も、先にキューの端点を返してから再試行する。 */
    if (!inherited || reserve_handles(inherited + 4)) {
        __pacha_files_disconnect();
        if (reserve_handles(inherited + 4)) return -EMFILE;
    }
    for (size_t i = 0; i < files->count; ++i) {
        struct slot *s = &files->slots[i];
        if (s->fd < 3) {
            continue;
        }
        s->child = inherit_file(port, s->fd);
        if (s->child < 0) {
            int error = s->child;
            files_split(0);
            return error;
        }
    }
    return 0;
}

static long input(registers *r)
{
    for (;;) {
        job_clear();
        long n = __pachaos_native_syscall(r->rax, 0, r->rsi, r->rdx, 0, 0, 0);
        if (n != -EAGAIN) {
            return n;
        }
        if (job_interrupted()) {
            return -EINTR;
        }
        _Alignas(8) struct pacha_watch watches[] = {
            {0, PACHA_READABLE | PACHA_PEER_CLOSED},
            {job_port(), PACHA_READABLE | PACHA_PEER_CLOSED},
        };
        struct pacha_once wait = {{(uintptr_t)watches, 2}, PACHA_FOREVER};
        runtime_unlock();
        int rc = pacha_sys_wait_once(wait);
        runtime_lock();
        if (rc < 0) {
            return -EINTR;
        }
    }
}

/* Linux の dirfd は int。EDI 経由の AT_FDCWD は RDI の上位 32 ビットが 0 になる。 */
static int dirfd(int dir, const char *path)
{
    if (dir == AT_FDCWD || (path && *path == '/')) {
        return AT_FDCWD;
    }
    return native_file(dir);
}

int __pacha_file_handle(int, uint64_t *);
long __pacha_exchange(kb2_fs_request_t, const void *, size_t, void *, size_t);

/* 相対範囲は待機前に一度だけ確定する。FileD にゲストのポインタは渡さない。 */
static long record_lock(int index, int fd, int cmd, struct flock *arg)
{
    if (!guest_accessible(arg, sizeof *arg, PACHA_VM_READ)) return -EFAULT;
    struct flock lock = *arg;
    bool is_ofd = cmd == F_OFD_GETLK || cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW;
    if (is_ofd && lock.l_pid) return -EINVAL;
    bool query = cmd == F_GETLK || cmd == F_OFD_GETLK;
    bool wait = cmd == F_SETLKW || cmd == F_OFD_SETLKW;
    off_t base = 0;
    if (lock.l_whence == SEEK_CUR) {
        base = __pachaos_native_syscall(SYS_lseek, fd, 0, SEEK_CUR, 0, 0, 0);
        if (base < 0) return base;
    } else if (lock.l_whence == SEEK_END) {
        struct stat st;
        int rc = backing_stat(fd, "", AT_EMPTY_PATH, &st);
        if (rc) return rc;
        base = st.st_size;
    } else if (lock.l_whence != SEEK_SET) {
        return -EINVAL;
    }
    if (__builtin_add_overflow(base, lock.l_start, &lock.l_start)) return -EOVERFLOW;
    if (lock.l_start < 0) return -EINVAL;
    kb2_fs_request_t q = {.opcode = KB2_FILESYSTEM_OP_FCNTL,
        .flags = query ? cmd : is_ofd ? F_OFD_SETLK : F_SETLK, .mode = lock.l_type,
        .offset = lock.l_start, .length = lock.l_len};
    uint64_t ofd = files->slots[index].ofd;
    for (;;) {
        int rc = __pacha_file_handle(fd, &q.handle);
        if (rc) return rc;
        unsigned char data[KB2_FILESYSTEM_RECORD_LOCK_SIZE];
        if (query) {
            rc = __pacha_exchange(q, NULL, 0, data, sizeof data);
            if (rc) return rc;
            kb2_fs_record_lock_t found;
            if (kb2_fs_record_lock_decode(data, sizeof data, &found)) return -EPROTO;
            if (!guest_accessible(arg, sizeof *arg, PACHA_VM_WRITE)) return -EFAULT;
            arg->l_type = found.type;
            if (found.type != F_UNLCK) {
                arg->l_whence = SEEK_SET;
                arg->l_start = found.start;
                arg->l_len = found.length;
                arg->l_pid = found.pid;
            }
            return 0;
        }
        rc = __pacha_exchange(q, NULL, 0, NULL, 0);
        if (!wait || rc != -EAGAIN) return rc;
        /* ストレージのワーカーを占有せず、別スレッドの close も許す。 */
        if (job_interrupted()) return -EINTR;
        rc = job_wait(SIGNAL_CHANGED, monotonic_ns() + 1000000);
        if (rc && rc != -ETIMEDOUT) return rc;
        if (native_file(index) != fd || files->slots[index].ofd != ofd) return -EBADF;
    }
}

long file_call_linux(registers *r)
{
    int error = grow(2);
    if (error) {
        return error;
    }
    long result;
    if (virtual_path(r, &result)) {
        return result;
    }
    return backing_call(r);
}

long backing_call(registers *r)
{
    int error;
    long result;
    long n = r->rax, a = r->rdi, b = r->rsi, c = r->rdx, d = r->r10, e = r->r8, f = r->r9;
    switch (n) {
    case SYS_kcmp:
        if (a != process_id() || a != b) {
            return -ESRCH;
        }
        if (c) {
            return -EINVAL;
        }
        if (r->r10 >= files->count || r->r8 >= files->count || !files->slots[d].ofd ||
            !files->slots[e].ofd) {
            return -EBADF;
        }
        if (files->slots[d].ofd == files->slots[e].ofd) {
            return 0;
        }
        return files->slots[d].ofd < files->slots[e].ofd ? 1 : 2;
    case SYS_close_range: {
        enum { UNSHARE = 2, CLOEXEC = 4 };
        unsigned first = a, last = b, flags = c;
        if (first > last || flags & ~(UNSHARE | CLOEXEC)) {
            return -EINVAL;
        }
        if (flags & UNSHARE) {
            int error = files_unshare();
            if (error) {
                return error;
            }
        }
        for (size_t i = first; i < files->count && i <= last; ++i) {
            if (!files->slots[i].stream && files->slots[i].fd < 0) {
                continue;
            }
            if (flags & CLOEXEC) {
                files->slots[i].flags |= FD_CLOEXEC;
            } else {
                drop(i);
            }
        }
        return 0;
    }
    case SYS_socket:
        /* デバイス通知のポートは NIC の委譲に関係なくセッション内で管理する。 */
        if (a == AF_NETLINK && (c == LPRS_KOBJECT_UEVENT || !launch_info()->network))
            return unix_create(r);
        if (a != AF_UNIX) {
            return network_open(r);
        }
    case SYS_socketpair:
        return unix_create(r);
    case SYS_readlinkat:
        a = dirfd(a, (void *)b);
        return __pachaos_native_syscall(n, a, b, c, d, 0, 0);
    case SYS_readlink:
    case SYS_mkdir:
    case SYS_rmdir:
        return __pachaos_native_syscall(n, a, b, c, d, e, f);
    case SYS_memfd_create:
        return memfd_new((void *)a, b);
    case SYS_mknod:
    case SYS_mknodat:
        return fifo_path(r);
    case SYS_open:
    case SYS_openat:
    case SYS_stat:
    case SYS_lstat:
    case SYS_unlink:
    case SYS_unlinkat:
    case SYS_newfstatat: {
        if ((n == SYS_open || n == SYS_openat) && reserve_handles(5)) {
            return -EMFILE;
        }
        long rc = unix_path(r);
        if (rc == -ENOENT) {
            rc = fifo_path(r);
        }
        if (rc != -ENOENT) {
            return rc;
        }
        if (n == SYS_stat || n == SYS_lstat) {
            if (!single_thread()) {
                const char *path = (const char *)a;
                struct stat *out = (struct stat *)b;
                int fl = n == SYS_lstat ? AT_SYMLINK_NOFOLLOW : 0;
                runtime_unlock();
                long r_stat = backing_stat(AT_FDCWD, path, fl, out);
                runtime_lock();
                return r_stat;
            }
            return backing_stat(AT_FDCWD, (void *)a, n == SYS_lstat ? AT_SYMLINK_NOFOLLOW : 0,
                                (void *)b);
        }
        if (n == SYS_newfstatat) {
            int dfd = dirfd(a, (void *)b);
            if (!single_thread()) {
                const char *path = (const char *)b;
                struct stat *out = (struct stat *)c;
                runtime_unlock();
                long r_stat = backing_stat(dfd, path, d, out);
                runtime_lock();
                return r_stat;
            }
            return backing_stat(dfd, (void *)b, d, (void *)c);
        }
        if (n == SYS_unlink) {
            return __pachaos_native_syscall(n, a, b, c, d, e, f);
        }
        break;
    }
    case SYS_pipe:
    case SYS_pipe2:
    case SYS_eventfd:
    case SYS_eventfd2:
    case SYS_signalfd:
    case SYS_signalfd4:
    case SYS_timerfd_create:
    case SYS_epoll_create:
    case SYS_epoll_create1:
        if (reserve_handles(5)) {
            return -EMFILE;
        }
        return stream_create(r);
    case SYS_poll:
    case SYS_ppoll:
    case SYS_select:
    case SYS_pselect6:
    case SYS_epoll_ctl:
    case SYS_epoll_wait:
    case SYS_epoll_pwait:
    case SYS_epoll_pwait2:
        return multiplex(r);
    }
    if (n == SYS_open || n == SYS_openat) {
        int index = available(0);
        if (index < 0) {
            return index;
        }
        const char *path = (const char *)(n == SYS_open ? a : b);
        if (n == SYS_openat) {
            a = dirfd(a, (void *)b);
        }
        int fd = __pachaos_native_syscall(n, a, b, c, d, e, f);
        if (fd < 0) {
            return fd;
        }
        int flags = (n == SYS_open ? b : c) & O_CLOEXEC ? FD_CLOEXEC : 0;
        char full[4096];
        if (monitor_path(n == SYS_open ? AT_FDCWD : (int)r->rdi, path, full)) {
            path = full;
        }
        files->slots[index] = (struct slot){fd, flags, -1, NULL, strdup(path), new_ofd()};
        return index;
    }
    if (n == SYS_mmap) {
        if (!(d & MAP_ANONYMOUS)) {
            struct description *memory = description_for(e);
            if (memory && memory->file && memory->file->device == DEV_ZERO) {
                return guest_mmap(a, b, c, d | MAP_ANONYMOUS, -1, 0, NULL);
            }
            if (memory && (memory->kind == MEMFILE || memory->drm)) {
                return guest_mmap(a, b, c, d, e, f, memory);
            }
            e = native_file(e);
            if (e < 0) {
                return -EBADF;
            }
        }
        return guest_mmap(a, b, c, d, e, f, NULL);
    }
    if (n == SYS_access) {
        return __pachaos_native_syscall(n, a, b, 0, 0, 0, 0);
    }
    if (n == SYS_faccessat || n == SYS_faccessat2) {
        return __pachaos_native_syscall(n, dirfd(a, (void *)b), b, c, d, 0, 0);
    }
    if (n == SYS_mkdirat || n == SYS_unlinkat) {
        return __pachaos_native_syscall(n, dirfd(a, (void *)b), b, c, d, e, f);
    }

    a = (int)a;
    int fd = native_file(a);
    struct description *s = description_for(a);
    if (fd < 0 && !s) {
        return -EBADF;
    }
    if (n == SYS_ioctl && (b == FIOCLEX || b == FIONCLEX)) {
        files->slots[a].flags = b == FIOCLEX ? FD_CLOEXEC : 0;
        return 0;
    }
    if (n == SYS_fstat && fd >= 3) {
        if (!single_thread()) {
            struct stat *out = (struct stat *)b;
            runtime_unlock();
            long rc = backing_stat(fd, "", AT_EMPTY_PATH, out);
            runtime_lock();
            return rc;
        }
        return backing_stat(fd, "", AT_EMPTY_PATH, (void *)b);
    }
    if (n == SYS_fadvise64) {
        if (b < 0 || c < 0 || (unsigned long)d > 5) {
            return -EINVAL;
        }
        return fd >= 3 || (s && s->kind == MEMFILE) ? 0 : -ESPIPE;
    }
    if ((!s || (s->kind != LOCAL_SOCKET && s->kind != NETWORK_SOCKET)) &&
        ((n >= SYS_connect && n <= SYS_getsockopt) || n == SYS_accept4 || n == SYS_sendmmsg ||
         n == SYS_recvmmsg)) {
        return -ENOTSOCK;
    }
    if (!s && fd < 3 && launch_info()->terminal) {
        if (n == SYS_fcntl && b == F_GETFL) {
            return O_RDWR;
        }
        if (n != SYS_close && n != SYS_dup && n != SYS_dup2 && n != SYS_dup3 &&
            n != SYS_fcntl) {
            return terminal_call(NULL, r);
        }
    }
    switch (n) {
    case SYS_close:
        return drop(a);
    case SYS_read:
    case SYS_readv:
        if (!fd) {
            return input(r);
        }
        break;
    case SYS_dup:
        return duplicate(a, available(0), 0);
    case SYS_dup2:
    case SYS_dup3:
        if (n == SYS_dup3 && (c & ~O_CLOEXEC || a == b)) {
            return -EINVAL;
        }
        if (a == b) {
            return a;
        }
        if ((unsigned long)b >= nofile_limit()) {
            return -EBADF;
        }
        error = grow(b);
        if (error) {
            return error;
        }
        return duplicate(a, b, n == SYS_dup3 && c ? FD_CLOEXEC : 0);
    case SYS_fcntl:
        if (!s && fd >= 3 && (b == F_GETLK || b == F_SETLK || b == F_SETLKW ||
                              b == F_OFD_GETLK || b == F_OFD_SETLK || b == F_OFD_SETLKW))
            return record_lock(a, fd, b, (void *)c);
        if (b == F_GETFD) {
            return files->slots[a].flags;
        }
        if (b == F_SETFD) {
            files->slots[a].flags = c & FD_CLOEXEC;
            return 0;
        }
        if (b == F_DUPFD || b == F_DUPFD_CLOEXEC) {
            if ((unsigned long)c >= nofile_limit()) {
                return -EINVAL;
            }
            return duplicate(a, available(c), b == F_DUPFD ? 0 : FD_CLOEXEC);
        }
        if (!s && fd < 3 && b == F_GETFL) {
            return fd ? O_WRONLY : O_RDONLY;
        }
        break;
    }
    if (s) {
        /* 待機中に別スレッドが番号を閉じても、開始済みの操作は同じ記述を使う。 */
        ++s->refs;
        if (s->kind == LOCAL_SOCKET) {
            result = unix_call(s, r);
        } else if (s->kind == NETWORK_SOCKET || s->kind == NETWORK_TUN) {
            result = network_call(s, r);
        } else if (s->kind == TERMINAL) {
            result = terminal_call(s, r);
        } else if (s->kind == INPUT_DEVICE) {
            result = input_call(s, r);
        } else if (s->kind == VIRTUAL) {
            if (s->drm && n == SYS_ioctl)
                result = drm_ioctl(s->drm, b, (void *)c);
            else if (s->drm && n == SYS_read)
                result = drm_read(s->drm, s, (void *)b, c);
            else
                result = virtual_io(s, r);
        } else if (s->kind == DMA_BUF) {
            result = n == SYS_ioctl ? -ENOTTY : -EINVAL;
        } else if (s->kind == MEMFILE) {
            result = memfd_call(s, r);
        } else {
            result = stream_call(s, r);
        }
        release_stream(s);
        return result;
    }
    /* bash はスクリプト全体を一度の read で読む。通常ファイルと
     * fsck 用の ESP では共有窓の境界を EOF として返さない。
     * パイプや端末は再読でブロックし得るので対象外。 */
    bool regular_read = false;
    if (fd >= 3 && c > 65536 && (n == SYS_read || n == SYS_pread64)) {
        struct stat st;
        regular_read = !backing_stat(fd, "", AT_EMPTY_PATH, &st) &&
                       S_ISREG(st.st_mode) && st.st_size > 65536;
    }
    if (fd >= 3 && c > 65536 &&
        (n == SYS_pread64 || n == SYS_pwrite64 || n == SYS_read || n == SYS_write) &&
        (regular_read || (file_name(a) && !strcmp(file_name(a), "/run/pacha-esp/volume")))) {
        int writing = n == SYS_write || n == SYS_pwrite64;
        int positioned = n == SYS_pread64 || n == SYS_pwrite64;
        if (positioned && (d < 0 || d > INT64_MAX - c)) return -EINVAL;
        if (!guest_accessible((void *)b, c, writing ? PACHA_VM_READ : PACHA_VM_WRITE))
            return -EFAULT;
        long done = 0;
        while (done < c) {
            long chunk = c - done > 65536 ? 65536 : c - done;
            long rc = __pachaos_native_syscall(n, fd, b + done, chunk,
                                               positioned ? d + done : 0, 0, 0);
            if (rc <= 0) return done ? done : rc;
            done += rc;
            if (rc < chunk) break;
        }
        return done;
    }
    if (!single_thread() && fd >= 3 &&
        (n == SYS_pread64 || n == SYS_pwrite64 || n == SYS_read || n == SYS_write)) {
        runtime_unlock();
        long rc = __pachaos_native_syscall(n, fd, b, c, d, e, f);
        runtime_lock();
        return rc;
    }
    return __pachaos_native_syscall(n, fd, b, c, d, e, f);
}

void close_stream(int index)
{
    drop(index);
}

static void visit_queues(struct description *s, int closing)
{
    for (struct description *q = queues; q; q = q->queue_next) {
        update_queue(q, s, closing);
    }
}

void forget_stream(struct description *s)
{
    if (s->watches || s->kind == QUEUE) {
        visit_queues(s, 1);
    }
}
void stream_changed(struct description *s)
{
    if (s->watches) {
        visit_queues(s, 0);
    }
}

int file_limit(void)
{
    return files->count;
}

int file_alias(int fd, int flags)
{
    int original = native_file(fd);
    int cloexec = flags & O_CLOEXEC ? FD_CLOEXEC : 0;
    /* libudev opens sysfs attributes with O_PATH and reopens them for
     * reading through procfs. Duplicating the path handle preserves O_PATH
     * and makes the subsequent uevent read fail with EBADF. */
    struct description *s = description_for(fd);
    if (s && s->file && (s->state->flags & O_PATH) &&
        ((!strncmp(s->file->path, "/sys/", 5) && S_ISREG(s->file->st.st_mode) &&
          s->file->device == TEXT) || input_data_path(s->file->path) || seat_path(s->file->path) ||
         s->file->device == DEV_INPUT)) {
        registers request = {.rax = SYS_open, .rdi = (uintptr_t)s->file->path, .rsi = flags};
        long result;
        return virtual_path(&request, &result) ? result : -ESTALE;
    }
    if (original < 3)
        return duplicate(fd, available(0), cloexec);

    /* /proc/self/fd/N の open は dup と異なり、新しいアクセスモードと
     * 読み書き位置を持つ。O_PATH で得た通常ファイルにも適用する。 */
    struct stat before, after;
    int rc = backing_stat(original, "", AT_EMPTY_PATH, &before);
    if (rc) return rc;
    if (!S_ISREG(before.st_mode)) return duplicate(fd, available(0), cloexec);
    if (flags & O_DIRECTORY) return -ENOTDIR;
    if (flags & O_PATH) flags &= O_PATH | O_CLOEXEC;
    const char *path = files->slots[fd].name;
    if (!path || *path != '/') return -ESTALE;
    char full[4096];
    if (resolve_path(AT_FDCWD, path, full) != 0) return -EOPNOTSUPP;

    /* FileD の保存名は rename 後に別の inode を指し得る。作成・切り詰めは
     * 行わず、呼出元の資格情報で開いた FD 自身を照合してから公開する。 */
    if (flags & O_TRUNC) return -EOPNOTSUPP;
    rc = backing_stat(AT_FDCWD, path, 0, &after);
    if (rc) return rc;
    if (before.st_dev != after.st_dev || before.st_ino != after.st_ino) return -ESTALE;
    registers request = {.rax = SYS_open, .rdi = (uintptr_t)path,
                         .rsi = flags & ~(O_CREAT | O_EXCL)};
    int opened = backing_call(&request);
    if (opened < 0) return opened;
    int native = native_file(opened);
    rc = native < 3 ? -ESTALE : backing_stat(native, "", AT_EMPTY_PATH, &after);
    if (!rc && (before.st_dev != after.st_dev || before.st_ino != after.st_ino))
        rc = -ESTALE;
    if (rc) {
        drop(opened);
        return rc;
    }
    return opened;
}

const char *file_name(int fd)
{
    if (files->slots[fd].name) {
        return files->slots[fd].name;
    }
    struct description *s = description_for(fd);
    if (!s) {
        return launch_info()->terminal ? INITIAL_SLAVE : "pipe:[stdio]";
    }
    if (s->file) {
        return s->file->path;
    }
    switch (s->kind) {
    case PIPE_IN:
    case PIPE_OUT:
    case FIFO:
        return "pipe:[anonymous]";
    case INPUT_DEVICE:
        return s->token ? "/dev/input/event1" : "/dev/input/event0";
    case NOTIFY:
        return "anon_inode:inotify";
    case PIDFD:
        return "anon_inode:[pidfd]";
    case LOCAL_SOCKET:
        return "socket:[unix]";
    case TERMINAL:
        return terminal_name(s);
    case NETWORK_TUN:
        return "/dev/net/tun";
    case NETWORK_SOCKET:
        return "socket:[network]";
    case DMA_BUF: return "/dmabuf:";
    case MEMFILE:
        return "/memfd:anonymous (deleted)";
    case QUEUE:
        return "anon_inode:[eventpoll]";
    case COUNTER:
        return "anon_inode:[eventfd]";
    case TIMER:
        return "anon_inode:[timerfd]";
    case SIGNALS:
        return "anon_inode:[signalfd]";
    default:
        return "anon_inode";
    }
}
