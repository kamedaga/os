#include "fifo.h"
#include "session_credentials.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

/* 名前の寿命と接続の寿命を分ける。unlink 後も開いている端点は同じ
 * パイプを使い、最後の利用者が閉じた時点で未読データを破棄する。 */
struct named_pipe {
    struct named_pipe *next;
    char name[52];
    int mode, readers, writers;
    unsigned uid, gid;
    struct pacha_pair ends;
};

struct fifo_ref {
    struct fifo_ref *next;
    struct named_pipe *pipe;
    int pid, id, access;
    bool connected;
};

void fifo_path_lengths(const struct fifo_table *table, uint64_t lengths[2])
{
    for (const struct named_pipe *p = table->names; p; p = p->next)
        if (*p->name) lprs_record_length(lengths, strlen(p->name) + 2);
}

void fifo_path_bloom(const struct fifo_table *table, uint64_t bloom[8])
{
    for (const struct named_pipe *p = table->names; p; p = p->next)
        if (*p->name) lprs_bloom_record(bloom, p->name, (unsigned)strlen(p->name));
}

static void prune(struct fifo_table *table, struct named_pipe *pipe)
{
    if (pipe->readers || pipe->writers) {
        return;
    }
    if (pipe->ends.first >= 0) {
        pacha_sys_fd_close(pipe->ends.first);
        pacha_sys_fd_close(pipe->ends.second);
        pipe->ends = (struct pacha_pair){-1, -1};
    }
    if (*pipe->name) {
        return;
    }
    struct named_pipe **link = &table->names;
    while (*link != pipe) {
        link = &(*link)->next;
    }
    *link = pipe->next;
    free(pipe);
}

static void add_ref(struct fifo_table *table, struct fifo_ref *ref)
{
    ref->next = table->refs;
    table->refs = ref;
    struct named_pipe *pipe = ref->pipe;
    if (ref->access != O_WRONLY) {
        ++pipe->readers;
    }
    if (ref->access != O_RDONLY) {
        ++pipe->writers;
    }
    /* 相手が open 直後に close しても、成立した待ち合わせを取り消さない。 */
    if (pipe->readers && pipe->writers) {
        for (struct fifo_ref *r = table->refs; r; r = r->next) {
            if (r->pipe == pipe) {
                r->connected = true;
            }
        }
    }
}

static void remove_ref(struct fifo_table *table, struct fifo_ref **link)
{
    struct fifo_ref *r = *link;
    *link = r->next;
    if (r->access != O_WRONLY) {
        --r->pipe->readers;
    }
    if (r->access != O_RDONLY) {
        --r->pipe->writers;
    }
    prune(table, r->pipe);
    free(r);
}

bool fifo_exit(struct fifo_table *table, int pid)
{
    bool removed = false;
    struct fifo_ref **link = &table->refs;
    while (*link) {
        if ((*link)->pid == pid) {
            remove_ref(table, link);
            removed = true;
        } else {
            link = &(*link)->next;
        }
    }
    return removed;
}

int fifo_inherit(struct fifo_table *table, int parent, int child)
{
    for (struct fifo_ref *r = table->refs; r; r = r->next) {
        if (r->pid != parent) {
            continue;
        }
        struct fifo_ref *copy = malloc(sizeof *copy);
        if (!copy) {
            fifo_exit(table, child);
            return -ENOMEM;
        }
        *copy = *r;
        copy->pid = child;
        add_ref(table, copy);
    }
    return 0;
}

static int open_pipe(struct fifo_table *table, struct named_pipe *pipe, int pid, int flags,
                     struct pacha_message *response)
{
    int access = flags & O_ACCMODE;
    if (access > O_RDWR) {
        return -EINVAL;
    }
    if ((flags & O_CREAT) && (flags & O_EXCL)) {
        return -EEXIST;
    }
    if (access == O_WRONLY && (flags & O_NONBLOCK) && !pipe->readers) {
        return -ENXIO;
    }
    if (table->last_id == INT32_MAX) {
        return -EMFILE;
    }
    struct fifo_ref *r = calloc(1, sizeof *r);
    if (!r) {
        return -ENOMEM;
    }
    unsigned read = PACHA_R_READ | PACHA_R_WAIT | PACHA_R_TRANSFER | PACHA_R_INSPECT;
    unsigned write = PACHA_R_WRITE | PACHA_R_WAIT | PACHA_R_TRANSFER | PACHA_R_INSPECT;
    if (pipe->ends.first < 0) {
        struct pacha_pair_create req = {{{-1, 0, read | PACHA_R_TRANSFER}, PACHA_IO_BYTES},
                                        write | PACHA_R_TRANSFER};
        if (pacha_sys_io_pipe(req, &pipe->ends)) {
            free(r);
            return -ENOMEM;
        }
    }
    if (access != O_WRONLY) {
        ipc_attach(response, pipe->ends.first, read);
    }
    if (access != O_RDONLY) {
        ipc_attach(response, pipe->ends.second, write);
    }
    *r = (struct fifo_ref){.pid = pid, .id = ++table->last_id, .pipe = pipe, .access = access};
    add_ref(table, r);
    return r->id;
}

int fifo_request(struct fifo_table *table, int pid, const struct file_credentials *ids,
                 unsigned mask, const struct lprs_path *msg, struct pacha_message *response,
                 struct lprs_response *reply)
{
    struct lprs_request req = msg->request;
    if (req.op == LPRS_FIFO_STATE || req.op == LPRS_FIFO_CLOSE) {
        struct fifo_ref **link = &table->refs;
        while (*link && ((*link)->pid != pid || (*link)->id != req.target)) {
            link = &(*link)->next;
        }
        if (!*link) {
            return -EBADF;
        }
        if (req.op == LPRS_FIFO_CLOSE) {
            remove_ref(table, link);
            return 0;
        }
        struct fifo_ref *r = *link;
        return (r->connected ? FIFO_CONNECTED : 0) | (r->pipe->readers ? FIFO_READERS : 0) |
               (r->pipe->writers ? FIFO_WRITERS : 0);
    }
    if (!msg->path[0] || !memchr(msg->path, 0, sizeof msg->path)) {
        return -EINVAL;
    }
    struct named_pipe *p = table->names;
    while (p && strcmp(p->name, msg->path)) {
        p = p->next;
    }
    if (req.op == LPRS_FIFO_CREATE) {
        if (p) {
            return -EEXIST;
        }
        p = calloc(1, sizeof *p);
        if (!p) {
            return -ENOMEM;
        }
        strcpy(p->name, msg->path);
        p->ends = (struct pacha_pair){-1, -1};
        p->mode = req.value & 0777 & ~mask;
        p->uid = ids->user.fs;
        p->gid = ids->group.fs;
        p->next = table->names;
        table->names = p;
        return 0;
    }
    if (!p) {
        return -ENOENT;
    }
    if (req.op == LPRS_FIFO_STAT) {
        reply->uid = p->uid;
        reply->gid = p->gid;
        return p->mode;
    }
    if (req.op == LPRS_FIFO_UNLINK) {
        if (!may_use_capability(ids, LC_FOWNER) && ids->user.fs != p->uid) {
            return -EPERM;
        }
        *p->name = 0;
        prune(table, p);
        return 0;
    }
    if (!can_open(ids, p->uid, p->gid, p->mode, req.value)) {
        return -EACCES;
    }
    if (req.op == LPRS_FIFO_OPEN) {
        return open_pipe(table, p, pid, req.value, response);
    }
    return -EINVAL;
}
