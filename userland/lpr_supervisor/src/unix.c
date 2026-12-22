#define _GNU_SOURCE
#include "policy.h"
#include "unix.h"
#include "session_credentials.h"
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

struct address { unsigned length; unsigned char bytes[108]; };
struct owner { int pid; unsigned uid, gid; };
/* 開いたときの主体は送信者・受信者とは独立に記録する。
 * 同じ記述を複数回受け取ると、最後に閉じるまで同じラベルを参照する。 */
struct origin {
    struct origin *next;
    uint64_t ofd;
    int kind;
    unsigned refs;
    char opener[FILE_CONTEXT_BYTES];
    char object[FILE_CONTEXT_BYTES];
};

struct local_socket;

/* 送信準備中、受信キュー、受取待ちのいずれか一か所だけが FD を所有する。 */
struct right {
    struct right *next;
    struct local_socket *socket;
    unsigned refs;
    struct origin origin;
    int kind, fd[2];
    uint64_t rights[2], handle, ofd;
};
struct packet {
    struct packet *next;
    struct address source;
    struct owner sender;
    struct right *rights;
    size_t length, offset;
    unsigned char data[];
};
struct local_socket {
    struct local_socket *next, *pending, *last, *sibling;
    int id, type, peer, backlog, waiting;
    bool listening, shut_read, shut_write, passcred, marked;
    struct address name, remote;
    char opener[FILE_CONTEXT_BYTES];
    char label[FILE_CONTEXT_BYTES];
    char peer_label[FILE_CONTEXT_BYTES];
    struct owner creator, partner;
    struct packet *head, *tail;
    size_t bytes, packets;
};
struct binding {
    struct binding *next;
    struct address name;
    struct owner owner;
    unsigned mode;
    int id;
};
struct reference {
    struct reference *next;
    struct local_socket *socket;
};
struct client {
    struct client *next;
    int pid;
    struct origin *origins;
    struct reference *refs;
    struct unix_window *window;
    struct right *sending, *received;
};
struct unix_table {
    struct local_socket *sockets;
    struct binding *bindings;
    struct client *clients;
    int serial;
};

static void drop_right(struct right *r)
{
    if (--r->refs) return;
    for (int i = 0; i < 2; ++i)
        if (r->fd[i] >= 0) pacha_sys_fd_close(r->fd[i]);
    free(r);
}

static void drop_rights(struct right *r)
{
    while (r) {
        struct right *next = r->next;
        drop_right(r);
        r = next;
    }
}

static void remove_packet(struct local_socket *s)
{
    struct packet *p = s->head;
    s->head = p->next;
    if (!s->head) s->tail = NULL;
    s->bytes -= p->length - p->offset;
    --s->packets;
    drop_rights(p->rights);
    free(p);
}

static bool mark(struct local_socket *s)
{
    if (!s || s->marked) return false;
    s->marked = true;
    return true;
}

static bool mark_rights(struct right *r)
{
    bool changed = false;
    for (; r; r = r->next) changed |= mark(r->socket);
    return changed;
}

/* 相手の接続番号は弱参照。未 accept の子と SCM_RIGHTS は強参照。
 * 互いをキューに入れたソケットも、外から届かなくなればまとめて回収する。 */
static bool collect(struct unix_table *t)
{
    for (struct local_socket *s = t->sockets; s; s = s->next) s->marked = false;
    for (struct client *c = t->clients; c; c = c->next) {
        for (struct reference *r = c->refs; r; r = r->next) mark(r->socket);
        mark_rights(c->sending);
        mark_rights(c->received);
    }
    bool changed;
    do {
        changed = false;
        for (struct local_socket *s = t->sockets; s; s = s->next) {
            if (!s->marked) continue;
            for (struct local_socket *p = s->pending; p; p = p->sibling) changed |= mark(p);
            for (struct packet *p = s->head; p; p = p->next) changed |= mark_rights(p->rights);
        }
    } while (changed);
    bool removed = false;
    struct local_socket **link = &t->sockets;
    while (*link) {
        struct local_socket *s = *link;
        if (s->marked) { link = &s->next; continue; }
        struct binding **b = &t->bindings;
        while (*b) {
            struct binding *name = *b;
            if (name->id == s->id && !name->name.bytes[0]) {
                *b = name->next;
                free(name);
            } else b = &name->next;
        }
        *link = s->next;
        while (s->head) remove_packet(s);
        free(s);
        removed = true;
    }
    return removed;
}

static struct client *client(struct unix_table *t, int pid, bool create)
{
    for (struct client *c = t->clients; c; c = c->next)
        if (c->pid == pid) return c;
    if (!create) return NULL;
    struct client *c = calloc(1, sizeof *c);
    if (c) {
        c->next = t->clients;
        c->pid = pid;
        t->clients = c;
    }
    return c;
}

static struct origin *find_origin(struct client *c, uint64_t ofd)
{
    for (struct origin *entry = c->origins; entry; entry = entry->next) {
        if (entry->ofd == ofd) {
            return entry;
        }
    }
    return NULL;
}

static int retain_origin(struct client *c, const struct origin *source)
{
    struct origin *entry = find_origin(c, source->ofd);
    if (entry) {
        if (entry->kind != source->kind || strcmp(entry->opener, source->opener) ||
            strcmp(entry->object, source->object)) {
            return -ESTALE;
        }
        ++entry->refs;
        return 0;
    }
    entry = malloc(sizeof *entry);
    if (!entry) {
        return -ENOMEM;
    }
    *entry = *source;
    entry->refs = 1;
    entry->next = c->origins;
    c->origins = entry;
    return 0;
}

static void release_origin(struct client *c, uint64_t ofd)
{
    for (struct origin **link = &c->origins; *link; link = &(*link)->next) {
        struct origin *entry = *link;
        if (entry->ofd != ofd) {
            continue;
        }
        if (!--entry->refs) {
            *link = entry->next;
            free(entry);
        }
        return;
    }
}

static int open_origin(struct client *c, const struct file_credentials *ids,
                       struct unix_request q)
{
    if (!unix_tracks_description(q.arg) || (q.ofd >> 32) != (unsigned)c->pid ||
        find_origin(c, q.ofd)) {
        return -EINVAL;
    }
    struct origin entry = {.ofd = q.ofd, .kind = q.arg};
    strcpy(entry.opener, ids->security.context);
    const char *object = entry.opener;
    if (q.arg == UX_MEMORY) {
        object = ids->security.fscreate;
        if (!*object) {
            object = "system_u:object_r:file_t";
        }
    }
    strcpy(entry.object, object);
    return retain_origin(c, &entry);
}

static int acquire(struct client *c, struct local_socket *s)
{
    struct reference *r = malloc(sizeof *r);
    if (!r) return -ENOMEM;
    *r = (struct reference){c->refs, s};
    c->refs = r;
    return s->id;
}

static struct local_socket *owned(struct client *c, int id, bool remove)
{
    for (struct reference **link = &c->refs; *link; link = &(*link)->next) {
        struct reference *r = *link;
        if (r->socket->id != id) continue;
        struct local_socket *s = r->socket;
        if (remove) { *link = r->next; free(r); }
        return s;
    }
    return NULL;
}

int unix_inherit(struct unix_table *t, int parent, int child)
{
    struct client *p = t ? client(t, parent, false) : NULL;
    if (!p || (!p->refs && !p->origins)) return 0;
    struct client *c = client(t, child, true);
    if (!c) return -ENOMEM;
    for (struct origin *entry = p->origins; entry; entry = entry->next) {
        if (retain_origin(c, entry)) {
            return -ENOMEM;
        }
        c->origins->refs = entry->refs;
    }
    for (struct reference *r = p->refs; r; r = r->next)
        if (acquire(c, r->socket) < 0) return -ENOMEM;
    return 0;
}

int unix_exit(struct unix_table *t, int pid)
{
    if (!t) return 0;
    struct client **link = &t->clients;
    while (*link && (*link)->pid != pid) link = &(*link)->next;
    if (!*link) return 0;
    struct client *c = *link;
    *link = c->next;
    while (c->origins) {
        struct origin *entry = c->origins;
        c->origins = entry->next;
        free(entry);
    }
    unix_unmap(c->window);
    while (c->refs) owned(c, c->refs->socket->id, true);
    drop_rights(c->sending);
    drop_rights(c->received);
    free(c);
    collect(t);
    return 1;
}

static struct local_socket *lookup(struct unix_table *t, int id)
{
    if (id)
        for (struct local_socket *s = t->sockets; s; s = s->next)
            if (s->id == id) return s;
    return NULL;
}

static struct local_socket *create(struct unix_table *t, int type, struct owner who,
                                   const char *label)
{
    if (t->serial == INT32_MAX) return NULL;
    struct local_socket *s = calloc(1, sizeof *s);
    if (s) {
        s->id = ++t->serial;
        s->type = type;
        strcpy(s->label, label);
        s->creator = who;
        s->next = t->sockets;
        t->sockets = s;
    }
    return s;
}

static void connect_to(struct local_socket *s, struct local_socket *peer, struct owner who)
{
    s->peer = peer->id;
    s->remote = peer->name;
    strcpy(s->peer_label, peer->label);
    s->partner = who;
}

static struct binding **find_name(struct unix_table *t, const struct address *a)
{
    struct binding **link = &t->bindings;
    while (*link) {
        struct address *b = &(*link)->name;
        if (a->length == b->length && !memcmp(a->bytes, b->bytes, a->length)) break;
        link = &(*link)->next;
    }
    return link;
}

static int path_operation(struct unix_table *t, struct address *name,
                          const struct file_credentials *ids, int op, unsigned *uid, unsigned *gid)
{
    if (!t || !name->bytes[0]) return -ENOENT;
    struct binding **link = find_name(t, name);
    struct binding *b = *link;
    if (!b) return -ENOENT;
    if (op == U_STAT) {
        *uid = b->owner.uid;
        *gid = b->owner.gid;
        return b->mode;
    }
    if (!may_use_capability(ids, LC_FOWNER) && ids->user.fs != b->owner.uid) return -EPERM;
    *link = b->next;
    free(b);
    return 0;
}

/* 通常の短いパスは FIFO と同じ一度の照会で済ませる。ソケット未使用の
 * プロセスに対して送受信窓を作らない。 */
int unix_named(struct unix_table *t, const struct file_credentials *ids,
               const struct lprs_path *msg, struct lprs_response *reply)
{
    int op = msg->request.op;
    if (!t || !t->bindings || op > LPRS_FIFO_OPEN) return -ENOENT;
    size_t n = strnlen(msg->path, sizeof msg->path);
    if (!n || n == sizeof msg->path) return -ENOENT;
    struct address name = {.length = n + 2, .bytes = {'/'}};
    memcpy(name.bytes + 1, msg->path, n);
    int command = op == LPRS_FIFO_UNLINK ? U_UNLINK : U_STAT;
    int rc = path_operation(t, &name, ids, command, &reply->uid, &reply->gid);
    if (rc < 0) return rc;
    if (op == LPRS_FIFO_CREATE) return -EEXIST;
    if (op == LPRS_FIFO_OPEN) return -ENXIO;
    reply->status = 1;
    return rc;
}

static int connect_socket(struct unix_table *t, struct local_socket *s,
                          struct local_socket *dest, struct owner who)
{
    if (!dest) return -ECONNREFUSED;
    if (dest->type != s->type) return -EPROTOTYPE;
    if (s->type == SOCK_DGRAM) {
        connect_to(s, dest, dest->creator);
        return 0;
    }
    if (s->peer) return -EISCONN;
    if (s->listening) return -EINVAL;
    if (!dest->listening || dest->shut_read) return -ECONNREFUSED;
    if (dest->waiting >= dest->backlog) return -EAGAIN;
    int error = policy_check(s->label, dest->label, "unix_stream_socket", "connectto");
    if (error) {
        return error;
    }
    struct local_socket *child = create(t, s->type, dest->creator, dest->label);
    if (!child) return -ENOMEM;
    strcpy(child->opener, dest->opener);
    child->name = dest->name;
    child->passcred = dest->passcred;
    connect_to(child, s, who);
    connect_to(s, child, dest->creator);
    if (dest->last) dest->last->sibling = child;
    else dest->pending = child;
    dest->last = child;
    ++dest->waiting;
    return 0;
}

static int output_address(struct client *c, struct unix_result *out, struct address a)
{
    out->addrlen = a.length;
    memcpy(c->window->address, a.bytes, a.length);
    return 0;
}

static int accept_socket(struct client *c, struct local_socket *s, struct unix_result *out)
{
    if (!s->listening || s->shut_read) return -EINVAL;
    struct local_socket *child = s->pending;
    if (!child) return -EAGAIN;
    int id = acquire(c, child);
    if (id < 0) return id;
    s->pending = child->sibling;
    child->sibling = NULL;
    if (!s->pending) s->last = NULL;
    --s->waiting;
    output_address(c, out, child->remote);
    return id;
}

static int events(struct unix_table *t, struct local_socket *s)
{
    if (s->listening) return (s->pending ? POLLIN : 0) | (s->shut_read ? POLLHUP : 0);
    struct local_socket *peer = lookup(t, s->peer);
    bool stream = s->type != SOCK_DGRAM;
    bool eof = s->shut_read || (stream && (!peer || peer->shut_write));
    bool broken = s->shut_write || (stream && (!peer || peer->shut_read));
    int ready = s->head ? POLLIN : 0;
    if (eof) ready |= POLLIN | POLLRDHUP;
    if (broken || !peer || (peer->bytes < UNIX_BYTES && peer->packets < 256)) ready |= POLLOUT;
    if (broken && eof) ready |= POLLHUP;
    return ready;
}

static unsigned count_rights(struct right *r)
{
    unsigned n = 0;
    for (; r; r = r->next) ++n;
    return n;
}

/* 複数の FD を小さな IPC に分けて預かり、本文を投入した時点で一括公開する。 */
static int push(struct client *c, struct unix_request q, struct ipc_inbox *box,
                const char *sender)
{
    struct pacha_message *m = &box->delivery.message;
    if (q.arg < UX_FILE || q.arg > UX_URANDOM || count_rights(c->sending) >= UNIX_RIGHTS)
        return -EINVAL;
    struct local_socket *socket = q.arg == UX_SOCKET ? owned(c, q.id, false) : NULL;
    if (q.arg == UX_SOCKET && !socket) return -EBADF;
    if (m->count != unix_cap_count(q.arg)) return -EINVAL;
    for (unsigned i = 0; i < m->count; ++i)
        if (!(m->rights[i] & PACHA_R_TRANSFER)) return -EPERM;
    struct right *r = calloc(1, sizeof *r);
    if (!r) return -ENOMEM;
    r->refs = 1;
    r->socket = socket;
    if (unix_tracks_description(q.arg)) {
        struct origin *entry = find_origin(c, q.ofd);
        if (!entry || entry->kind != q.arg) {
            free(r);
            return -EBADF;
        }
        r->origin = *entry;
        r->origin.next = NULL;
    } else {
        strcpy(r->origin.opener, socket ? socket->opener : sender);
    }
    r->kind = q.arg;
    r->handle = q.handle;
    r->ofd = q.ofd;
    r->fd[1] = -1;
    for (unsigned i = 0; i < m->count; ++i) {
        r->rights[i] = m->rights[i];
        r->fd[i] = ipc_detach(box, i);
    }
    struct right **end = &c->sending;
    while (*end) end = &(*end)->next;
    *end = r;
    return 0;
}

static int send_packet(struct client *c, struct local_socket *s, struct local_socket *dest,
                       struct owner who, unsigned size)
{
    if (s->listening || s->shut_write) return -EPIPE;
    if (!dest) return s->type == SOCK_DGRAM ? -ECONNREFUSED : -EPIPE;
    if (s->type != dest->type) return -EPROTOTYPE;
    if (dest->shut_read) return -EPIPE;
    if (s->type == SOCK_DGRAM && dest->peer && dest->peer != s->id) return -EPERM;
    if (s->type == SOCK_STREAM && !size) return 0;
    unsigned room = UNIX_BYTES - dest->bytes;
    if (dest->packets >= 256 || (size > room && (s->type != SOCK_STREAM || !room))) return -EAGAIN;
    if (size > room) size = room;
    struct packet *p = calloc(1, sizeof *p + size);
    if (!p) return -ENOMEM;
    p->source = s->name;
    p->sender = who;
    p->length = size;
    memcpy(p->data, c->window->data, size);
    p->rights = c->sending;
    c->sending = NULL;
    if (dest->tail) dest->tail->next = p;
    else dest->head = p;
    dest->tail = p;
    dest->bytes += size;
    ++dest->packets;
    return size;
}

static int receive_packet(struct unix_table *t, struct client *c, struct local_socket *s,
                          struct unix_request q, struct unix_result *out)
{
    if (s->listening || (!s->peer && s->type != SOCK_DGRAM)) return -ENOTCONN;
    if (s->shut_read || (s->type == SOCK_STREAM && !q.length)) return 0;
    struct packet *p = s->head;
    if (!p) {
        struct local_socket *peer = lookup(t, s->peer);
        return s->type != SOCK_DGRAM && (!peer || peer->shut_write) ? 0 : -EAGAIN;
    }
    /* WAITALL でも、制御情報の境界、相手の終了、キュー満杯では
     * 読める分を返す。満杯のまま待つと送信者が続きを書けない。 */
    if (s->type == SOCK_STREAM && (q.arg & MSG_WAITALL) && !(q.arg & MSG_DONTWAIT) &&
        s->bytes < q.length && s->packets < 256 && !s->passcred) {
        struct local_socket *peer = lookup(t, s->peer);
        struct packet *boundary = p;
        while (boundary && !boundary->rights) boundary = boundary->next;
        if (peer && !peer->shut_write && !boundary) return -EAGAIN;
    }
    output_address(c, out, p->source);
    out->pid = p->sender.pid;
    out->uid = p->sender.uid;
    out->gid = p->sender.gid;
    out->passcred = s->passcred;
    unsigned copied = 0;
    while (p) {
        size_t left = p->length - p->offset;
        size_t n = left < q.length - copied ? left : q.length - copied;
        memcpy(c->window->data + copied, p->data + p->offset, n);
        copied += n;
        out->count = count_rights(p->rights);
        if (s->type != SOCK_STREAM) out->length = left;
        if (q.arg & MSG_PEEK) {
            if (!p->rights && s->type == SOCK_STREAM && !s->passcred &&
                copied < q.length && p->next && !p->next->rights) {
                p = p->next;
                continue;
            }
            /* 他プロセスが直後に受信しても、照会中の FD は最後まで保持する。 */
            c->received = p->rights;
            for (struct right *r = p->rights; r; r = r->next) ++r->refs;
            break;
        }
        if (p->rights) {
            c->received = p->rights;
            p->rights = NULL;
        }
        s->bytes -= n;
        p->offset += n;
        if (p->offset == p->length || s->type != SOCK_STREAM) remove_packet(s);
        /* 制御情報と対応するデータを次の送信の本文に混ぜない。 */
        if (s->type != SOCK_STREAM || copied == q.length || out->count || s->passcred) break;
        p = s->head;
        if (p && p->rights) break;
    }
    return copied;
}

/* FILE は受信側の FileD 接続が検査する。pipe は端ごとに方向が
 * 固定され、memfd は O_RDWR のため両方の許可を必要とする。 */
static int check_receiver(const char *receiver, const struct right *r)
{
    if (r->kind == UX_FILE) {
        return 0;
    }
    if (strcmp(receiver, r->origin.opener)) {
        int error = policy_check(receiver, r->origin.opener, "fd", "use");
        if (error) {
            return error;
        }
    }
    const char *object = r->origin.object;
    switch (r->kind) {
    case UX_READ:
        return policy_check(receiver, object, "fifo_file", "read");
    case UX_WRITE:
        return policy_check(receiver, object, "fifo_file", "write");
    case UX_MEMORY: {
        int error = policy_check(receiver, object, "file", "read");
        return error ? error : policy_check(receiver, object, "file", "write");
    }
    case UX_SOCKET: {
        const char *kind = r->socket->type == SOCK_DGRAM ?
                           "unix_dgram_socket" : "unix_stream_socket";
        int error = policy_check(receiver, r->socket->label, kind, "read");
        return error ? error : policy_check(receiver, r->socket->label, kind, "write");
    }
    default:
        return 0;
    }
}

static int dispatch(struct unix_table *t, struct client *c, const struct file_credentials *ids, unsigned mask,
                    struct unix_request q, struct unix_result *out, struct ipc_inbox *box)
{
    struct owner who = {c->pid, ids->user.effective, ids->group.effective};
    if (q.op != LPRS_UNIX || q.addrlen > 108 || q.length > UNIX_BYTES) return -EINVAL;
    if (q.cmd == U_OPEN_DESCRIPTION) {
        return open_origin(c, ids, q);
    }
    if (q.cmd == U_CLOSE_DESCRIPTION) {
        release_origin(c, q.ofd);
        return 0;
    }
    if (q.cmd == U_WINDOW) {
        int rw = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER;
        struct pacha_alloc alloc = {{LPRS_FACTORY, 0, rw}, UNIX_WINDOW};
        int fd = pacha_sys_memory_create(alloc);
        if (fd < 0) return -ENOMEM;
        struct unix_window *window = unix_map(fd, UNIX_WINDOW);
        if (!window) { pacha_sys_fd_close(fd); return -ENOMEM; }
        unix_unmap(c->window);
        c->window = window;
        return fd;
    }
    if (q.cmd == U_CLOSE) {
        if (!owned(c, q.id, true)) return -EBADF;
        collect(t);
        return 0;
    }
    if (!c->window) return -EINVAL;
    if (q.cmd == U_NEW || q.cmd == U_PAIR) {
        if (q.arg != SOCK_STREAM && q.arg != SOCK_SEQPACKET && q.arg != SOCK_DGRAM)
            return -ESOCKTNOSUPPORT;
        const char *label = ids->labels.sockcreate;
        if (!*label) {
            label = ids->security.context;
        }
        const char *kind = q.arg == SOCK_DGRAM ? "unix_dgram_socket" : "unix_stream_socket";
        int error = policy_check(ids->security.context, label, kind, "create");
        if (error) {
            return error;
        }
        struct local_socket *a = create(t, q.arg, who, label);
        if (!a || acquire(c, a) < 0) { collect(t); return -ENOMEM; }
        strcpy(a->opener, ids->security.context);
        if (q.cmd == U_PAIR) {
            struct local_socket *b = create(t, q.arg, who, label);
            if (!b || acquire(c, b) < 0) {
                owned(c, a->id, true);
                collect(t);
                return -ENOMEM;
            }
            strcpy(b->opener, ids->security.context);
            connect_to(a, b, who);
            connect_to(b, a, who);
            out->other = b->id;
        }
        return a->id;
    }
    if (q.cmd == U_PUSH) return push(c, q, box, ids->security.context);
    if (q.cmd == U_DISCARD) {
        drop_rights(c->received);
        drop_rights(c->sending);
        c->received = c->sending = NULL;
        out->other = collect(t);
        return 0;
    }
    if (q.cmd == U_POP) {
        struct right *r = c->received;
        if (!r) return -ENOENT;
        int error = check_receiver(ids->security.context, r);
        if (error) {
            return error;
        }
        if (r->origin.ofd) {
            error = retain_origin(c, &r->origin);
            if (error) {
                return error;
            }
        }
        if (r->socket) {
            out->other = acquire(c, r->socket);
            if (out->other < 0) return out->other;
        }
        out->handle = r->handle;
        out->ofd = r->ofd;
        return r->kind;
    }

    struct address name = {.length = q.addrlen};
    memcpy(name.bytes, c->window->address, q.addrlen);
    if (q.cmd == U_STAT || q.cmd == U_UNLINK)
        return path_operation(t, &name, ids, q.cmd, &out->uid, &out->gid);
    struct binding **link = q.addrlen ? find_name(t, &name) : NULL;
    struct binding *b = link ? *link : NULL;
    struct local_socket *s = owned(c, q.id, false);
    if (!s) return -EBADF;
    switch (q.cmd) {
    case U_BIND:
        if (!link || s->name.length) return -EINVAL;
        if (b) return -EADDRINUSE;
        b = calloc(1, sizeof *b);
        if (!b) return -ENOMEM;
        *b = (struct binding){.name = name, .owner = who, .mode = 0777 & ~mask, .id = s->id};
        *link = b;
        s->name = name;
        return 0;
    case U_LISTEN:
        if (s->type == SOCK_DGRAM) return -EOPNOTSUPP;
        if (!s->name.length || s->peer) return -EINVAL;
        s->backlog = q.arg < 0 || q.arg >= 4096 ? 4096 : q.arg + 1;
        s->listening = true;
        s->creator = who;
        return 0;
    case U_ACCEPT: return accept_socket(c, s, out);
    case U_CONNECT: case U_SEND:
        if (q.cmd == U_CONNECT && !link && s->type == SOCK_DGRAM) {
            s->peer = 0;
            s->remote.length = 0;
            s->peer_label[0] = 0;
            return 0;
        }
        if (link && !b) return name.bytes[0] ? -ENOENT : -ECONNREFUSED;
        if (b && b->name.bytes[0] && !can_open(ids, b->owner.uid, b->owner.gid, b->mode, O_WRONLY))
            return -EACCES;
        if (q.cmd == U_CONNECT)
            return b ? connect_socket(t, s, lookup(t, b->id), who) : -EINVAL;
        if (b && s->type != SOCK_DGRAM) return -EISCONN;
        if (!b && !s->peer && s->type == SOCK_DGRAM) return -ENOTCONN;
        struct local_socket *dest = lookup(t, b ? b->id : s->peer);
        if (dest && s->type == SOCK_DGRAM) {
            int error = policy_check(s->label, dest->label, "unix_dgram_socket", "sendto");
            if (error) {
                return error;
            }
        }
        /* SO_PEERCRED は接続時の実効 ID、SCM_CREDENTIALS は送信時の実 ID。 */
        who.uid = ids->user.real;
        who.gid = ids->group.real;
        return send_packet(c, s, dest, who, q.length);
    case U_RECV:
        if (c->received) return -EBUSY;
        return receive_packet(t, c, s, q, out);
    case U_NAME: return output_address(c, out, s->name);
    case U_PEER: return s->peer ? output_address(c, out, s->remote) : -ENOTCONN;
    case U_EVENTS: return events(t, s);
    case U_PASSCRED: s->passcred = !!q.arg; return 0;
    case U_PEERSEC:
        if (!s->peer_label[0] || s->type == SOCK_DGRAM) {
            return -ENOPROTOOPT;
        }
        out->length = strlen(s->peer_label);
        memcpy(c->window->data, s->peer_label, out->length);
        return 0;
    case U_INFO:
        out->type = s->type;
        out->listening = s->listening;
        out->passcred = s->passcred;
        out->pid = s->partner.pid;
        out->uid = s->partner.uid;
        out->gid = s->partner.gid;
        out->length = s->type == SOCK_STREAM ? s->bytes : s->head ? s->head->length : 0;
        return 0;
    case U_SHUT:
        if ((unsigned)q.arg > SHUT_RDWR) return -EINVAL;
        if (q.arg != SHUT_RD) s->shut_write = true;
        if (q.arg != SHUT_WR) {
            s->shut_read = true;
            while (s->head) remove_packet(s);
            collect(t);
        }
        return 0;
    default: return -EINVAL;
    }
}

bool unix_request(struct unix_table **table, int pid, const struct file_credentials *ids, unsigned mask,
                  struct ipc_inbox *box)
{
    struct unix_request q;
    memcpy(&q, box->delivery.message.data, sizeof q);
    if (!*table) *table = calloc(1, sizeof **table);
    struct client *c = *table ? client(*table, pid, true) : NULL;
    struct unix_result out = {0};
    int rc = c ? dispatch(*table, c, ids, mask, q, &out, box) : -ENOMEM;
    out.result = q.cmd == U_WINDOW && rc >= 0 ? 0 : rc;
    struct pacha_message reply;
    ipc_message(&reply, &out, sizeof out);
    if (rc >= 0 && q.cmd == U_WINDOW)
        ipc_attach(&reply, rc, PACHA_R_READ | PACHA_R_WRITE);
    if (rc >= 0 && q.cmd == U_POP) {
        struct right *r = c->received;
        for (int i = 0; i < 2; ++i)
            if (r->fd[i] >= 0) ipc_attach(&reply, r->fd[i], r->rights[i]);
    }
    int error = ipc_reply(box, &reply);
    if (rc < 0) return false;
    if (q.cmd == U_WINDOW) pacha_sys_fd_close(rc);
    if (q.cmd == U_POP) {
        struct right *r = c->received;
        if (error && r->origin.ofd) {
            release_origin(c, r->origin.ofd);
        }
        if (error && r->socket) owned(c, r->socket->id, true);
        c->received = r->next;
        drop_right(r);
        if (error) collect(*table);
    }
    return q.cmd == U_CLOSE || q.cmd == U_CONNECT || q.cmd == U_ACCEPT ||
           q.cmd == U_SEND || q.cmd == U_SHUT || (q.cmd == U_DISCARD && out.other) ||
           (q.cmd == U_RECV && !(q.arg & MSG_PEEK) && (rc || out.pid));
}
