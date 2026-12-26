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
#include <time.h>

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
    int kind, fd[UNIX_RIGHT_CAPS];
    uint64_t rights[UNIX_RIGHT_CAPS], handle, ofd;
};
struct packet {
    struct packet *next;
    struct address source;
    struct owner sender;
    struct timespec received;
    struct right *rights;
    size_t length, offset;
    unsigned char data[];
};
enum { WAKE_MAX = 16 };
struct socket_ids {
    int ids[WAKE_MAX];
    int count;
    bool overflow;
};
struct local_socket {
    struct local_socket *next, *id_next, *pending, *last, *sibling;
    int id, type, peer, backlog, waiting;
    bool listening, shut_read, shut_write, marked;
    bool passcred, passrights, passpidfd, reuseaddr, timestamp;
    bool wait_all;
    /* listen 中は接続待ち、それ以外はパケットの送信待ち。弱参照。 */
    struct socket_ids waiters;
    unsigned rcvbuf, sndbuf;
    int netlink_type, protocol;
    struct lprs_filter_insn *filter;
    unsigned instructions;
    struct lprs_nl_address local, destination;
    struct address name, remote;
    char opener[FILE_CONTEXT_BYTES];
    char label[FILE_CONTEXT_BYTES];
    char peer_label[FILE_CONTEXT_BYTES];
    struct owner creator, partner;
    struct packet *head, *tail;
    struct reference *owners;
    size_t bytes, packets;
};
struct binding {
    struct binding *next;
    struct address name;
    struct owner owner;
    unsigned mode;
    int id;
};
enum { UNIX_REF_BUCKETS = 32 };
struct reference {
    struct reference *next;
    struct reference *sock_prev, *sock_next;
    struct local_socket *socket;
    int pid;
};
struct client {
    struct client *next, *pid_next;
    int pid;
    struct origin *origins;
    struct reference *ref_by_id[UNIX_REF_BUCKETS];
    struct unix_window *window;
    struct right *sending, *received;
};
enum { UNIX_ID_BUCKETS = 1024, UNIX_PID_BUCKETS = 256 };
struct unix_table {
    struct local_socket *sockets;
    struct local_socket *by_id[UNIX_ID_BUCKETS];
    struct binding *bindings;
    struct client *clients;
    struct client *by_pid[UNIX_PID_BUCKETS];
    int serial;
};

static void drop_right(struct right *r)
{
    if (--r->refs) return;
    for (int i = 0; i < UNIX_RIGHT_CAPS; ++i)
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

struct wake_set {
    bool all;
    int pids[WAKE_MAX];
    int pid_count;
    struct socket_ids sockets;
};

static void wake_add_pid(struct wake_set *w, int pid)
{
    if (!w || !pid || w->all) return;
    for (int i = 0; i < w->pid_count; ++i)
        if (w->pids[i] == pid) return;
    if (w->pid_count < WAKE_MAX) w->pids[w->pid_count++] = pid;
    else w->all = true;
}

static void remember_socket(struct socket_ids *set, int id)
{
    if (!id || set->overflow) return;
    for (int i = 0; i < set->count; ++i)
        if (set->ids[i] == id) return;
    if (set->count < WAKE_MAX) set->ids[set->count++] = id;
    else set->overflow = true;
}

static void wake_add_socket(struct wake_set *w, int id)
{
    if (w && !w->all) remember_socket(&w->sockets, id);
}

static void wake_waiters(struct wake_set *w, struct local_socket *s)
{
    if (!w || !s->waiters.count) return;
    if (s->waiters.overflow) w->all = true;
    for (int i = 0; i < s->waiters.count; ++i)
        wake_add_socket(w, s->waiters.ids[i]);
    s->waiters.count = 0;
    s->waiters.overflow = false;
}

/* 相手の接続番号は弱参照。未 accept の子と SCM_RIGHTS は強参照。
 * 互いをキューに入れたソケットも、外から届かなくなればまとめて回収する。 */
static bool collect_peers(struct unix_table *t, struct wake_set *w)
{
    for (struct local_socket *s = t->sockets; s; s = s->next) s->marked = false;
    for (struct client *c = t->clients; c; c = c->next) {
        for (int b = 0; b < UNIX_REF_BUCKETS; ++b)
            for (struct reference *r = c->ref_by_id[b]; r; r = r->next)
                mark(r->socket);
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
    bool wake_peers = false;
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
        struct local_socket **id_link = &t->by_id[(unsigned)s->id & (UNIX_ID_BUCKETS - 1)];
        while (*id_link && *id_link != s) id_link = &(*id_link)->id_next;
        if (*id_link) *id_link = s->id_next;
        /* 共有中の記述と、未接続で名前もないソケットの解放では他の
         * 待機者の状態は変わらない。socketpair のデータグラムは片側が
         * 切断しても相手から参照され得るので、接続時の資格情報も見る。
         * SCM_RIGHTS 経由で同時に回収するソケットもすべて判定する。 */
        if (s->name.length || s->local.port || s->peer || s->partner.pid) {
            wake_waiters(w, s);
            if (w) {
                if (s->peer && !s->local.port)
                    wake_add_socket(w, s->peer);
                else if (s->type == SOCK_STREAM && !s->peer)
                    ; /* 待ち受け側の子ソケットは各自の peer を個別に起こす。 */
                else
                    w->all = true;
            }
            wake_peers = true;
        }
        while (s->head) remove_packet(s);
        free(s->filter);
        free(s);
    }
    return wake_peers;
}

static bool collect(struct unix_table *t)
{
    return collect_peers(t, NULL);
}

static struct client *client(struct unix_table *t, int pid, bool create)
{
    struct client **bucket = &t->by_pid[(unsigned)pid & (UNIX_PID_BUCKETS - 1)];
    for (struct client *c = *bucket; c; c = c->pid_next)
        if (c->pid == pid) return c;
    if (!create) return NULL;
    struct client *c = calloc(1, sizeof *c);
    if (c) {
        c->next = t->clients;
        t->clients = c;
        c->pid_next = *bucket;
        *bucket = c;
        c->pid = pid;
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
    struct reference **bucket = &c->ref_by_id[(unsigned)s->id & (UNIX_REF_BUCKETS - 1)];
    *r = (struct reference){
        .next = *bucket,
        .sock_prev = NULL,
        .sock_next = s->owners,
        .socket = s,
        .pid = c->pid,
    };
    if (s->owners) s->owners->sock_prev = r;
    s->owners = r;
    *bucket = r;
    return s->id;
}

static struct local_socket *owned(struct client *c, int id, bool remove)
{
    for (struct reference **link = &c->ref_by_id[(unsigned)id & (UNIX_REF_BUCKETS - 1)];
         *link; link = &(*link)->next) {
        struct reference *r = *link;
        if (r->socket->id != id) continue;
        struct local_socket *s = r->socket;
        if (remove) {
            *link = r->next;
            if (r->sock_prev) r->sock_prev->sock_next = r->sock_next;
            else s->owners = r->sock_next;
            if (r->sock_next) r->sock_next->sock_prev = r->sock_prev;
            free(r);
        }
        return s;
    }
    return NULL;
}

int unix_inherit(struct unix_table *t, int parent, int child)
{
    struct client *p = t ? client(t, parent, false) : NULL;
    if (!p) return 0;
    bool has_refs = false;
    for (int b = 0; b < UNIX_REF_BUCKETS; ++b)
        if (p->ref_by_id[b]) { has_refs = true; break; }
    if (!has_refs && !p->origins) return 0;
    struct client *c = client(t, child, true);
    if (!c) return -ENOMEM;
    for (struct origin *entry = p->origins; entry; entry = entry->next) {
        if (retain_origin(c, entry)) {
            return -ENOMEM;
        }
        c->origins->refs = entry->refs;
    }
    for (int b = 0; b < UNIX_REF_BUCKETS; ++b)
        for (struct reference *r = p->ref_by_id[b]; r; r = r->next)
            if (acquire(c, r->socket) < 0) return -ENOMEM;
    return 0;
}

static bool unix_exit_peers(struct unix_table *t, int pid, struct wake_set *w)
{
    if (!t) return false;
    struct client **link = &t->clients;
    while (*link && (*link)->pid != pid) link = &(*link)->next;
    if (!*link) return false;
    struct client *c = *link;
    *link = c->next;
    struct client **pid_link = &t->by_pid[(unsigned)pid & (UNIX_PID_BUCKETS - 1)];
    while (*pid_link && *pid_link != c) pid_link = &(*pid_link)->pid_next;
    if (*pid_link) *pid_link = c->pid_next;
    while (c->origins) {
        struct origin *entry = c->origins;
        c->origins = entry->next;
        free(entry);
    }
    unix_unmap(c->window);
    for (int b = 0; b < UNIX_REF_BUCKETS; ++b)
        while (c->ref_by_id[b]) owned(c, c->ref_by_id[b]->socket->id, true);
    drop_rights(c->sending);
    drop_rights(c->received);
    free(c);
    return collect_peers(t, w);
}

int unix_exit(struct unix_table *t, int pid)
{
    return unix_exit_peers(t, pid, NULL);
}

static struct local_socket *lookup(struct unix_table *t, int id)
{
    if (!id) return NULL;
    for (struct local_socket *s = t->by_id[(unsigned)id & (UNIX_ID_BUCKETS - 1)]; s; s = s->id_next)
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
        s->passrights = true;
        s->sndbuf = s->rcvbuf = UNIX_BYTES;
        strcpy(s->label, label);
        s->creator = who;
        s->next = t->sockets;
        t->sockets = s;
        struct local_socket **bucket = &t->by_id[(unsigned)s->id & (UNIX_ID_BUCKETS - 1)];
        s->id_next = *bucket;
        *bucket = s;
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
                          const struct file_credentials *ids, int op, unsigned mode,
                          unsigned *uid, unsigned *gid)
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
    if (op == U_CHMOD) {
        b->mode = mode & 0777;
        return 0;
    }
    *link = b->next;
    free(b);
    return 0;
}

void unix_path_lengths(const struct unix_table *t, uint64_t lengths[2])
{
    for (const struct binding *b = t->bindings; b; b = b->next)
        if (b->name.bytes[0]) lprs_record_length(lengths, b->name.length);
}

void unix_path_bloom(const struct unix_table *t, uint64_t bloom[8])
{
    for (const struct binding *b = t->bindings; b; b = b->next) {
        if (!b->name.bytes[0] || b->name.length < 2) continue;
        lprs_bloom_record(bloom, b->name.bytes, b->name.length - 1);
    }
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
    int rc = path_operation(t, &name, ids, command, 0, &reply->uid, &reply->gid);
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
    if (dest->waiting >= dest->backlog) {
        remember_socket(&dest->waiters, s->id);
        return -EAGAIN;
    }
    int error = policy_check(s->label, dest->label, "unix_stream_socket", "connectto");
    if (error) {
        return error;
    }
    struct local_socket *child = create(t, s->type, dest->creator, dest->label);
    if (!child) return -ENOMEM;
    strcpy(child->opener, dest->opener);
    child->name = dest->name;
    child->passcred = dest->passcred;
    child->passrights = dest->passrights;
    child->passpidfd = dest->passpidfd;
    child->reuseaddr = dest->reuseaddr;
    child->rcvbuf = dest->rcvbuf;
    child->sndbuf = dest->sndbuf;
    child->timestamp = dest->timestamp;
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

static int accept_socket(struct client *c, struct local_socket *s, struct unix_result *out,
                         struct wake_set *w)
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
    if (s->waiting < s->backlog) wake_waiters(w, s);
    output_address(c, out, child->remote);
    return id;
}

static bool has_room(const struct local_socket *s)
{
    return s->bytes < s->rcvbuf && s->packets < 256;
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
    if (broken || !peer || has_room(peer)) ready |= POLLOUT;
    /* poll は send が EAGAIN を返す前から空きを待てる。 */
    else if (s->type != SOCK_STREAM) remember_socket(&peer->waiters, s->id);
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
    if (q.arg < UX_FILE || q.arg > UX_DMA_BUF || count_rights(c->sending) >= UNIX_RIGHTS)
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
    for (int i = 0; i < UNIX_RIGHT_CAPS; ++i) r->fd[i] = -1;
    for (unsigned i = 0; i < m->count; ++i) {
        r->rights[i] = m->rights[i];
        r->fd[i] = ipc_detach(box, i);
    }
    struct right **end = &c->sending;
    while (*end) end = &(*end)->next;
    *end = r;
    return 0;
}

/* udev の classic BPF はパケット上の 32 ビット値をネットワーク順で読み、
 * マスクと定数比較で配信対象を選ぶ。未対応命令は取り付け時に拒否する。 */
enum { LOAD_WORD = 0x20, AND_K = 0x54, JEQ_K = 0x15, RET_K = 0x06 };

static int set_filter(struct local_socket *s, const void *data, unsigned length)
{
    unsigned n = length / sizeof *s->filter;
    if (!n || n > LPRS_FILTER_MAX || length != n * sizeof *s->filter) return -EINVAL;
    struct lprs_filter_insn *code = malloc(length);
    if (!code) return -ENOMEM;
    /* 書き換え可能な送信窓から一度だけコピーし、検査した命令だけを保持する。 */
    memcpy(code, data, length);
    for (unsigned i = 0; i < n; ++i) {
        const struct lprs_filter_insn *op = &code[i];
        if (op->code == RET_K) continue;
        if (i + 1 >= n) goto invalid;
        if (op->code == LOAD_WORD || op->code == AND_K) continue;
        if (op->code != JEQ_K || i + 1 + op->jt >= n || i + 1 + op->jf >= n)
            goto invalid;
    }
    free(s->filter);
    s->filter = code;
    s->instructions = n;
    return 0;
invalid:
    free(code);
    return -EINVAL;
}

static unsigned filtered_size(const struct local_socket *s, const unsigned char *data, unsigned size)
{
    uint32_t a = 0;
    for (unsigned i = 0; i < s->instructions; ++i) {
        const struct lprs_filter_insn *op = &s->filter[i];
        switch (op->code) {
        case LOAD_WORD:
            if (op->k > size || size - op->k < 4) return 0;
            memcpy(&a, data + op->k, sizeof a);
            a = __builtin_bswap32(a);
            break;
        case AND_K: a &= op->k; break;
        case JEQ_K: i += a == op->k ? op->jt : op->jf; break;
        case RET_K: return op->k < size ? op->k : size;
        }
    }
    return 0;
}

static int send_packet(struct client *c, struct local_socket *s, struct local_socket *dest,
                       struct owner who, const void *data, unsigned size,
                       const struct address *source, struct wake_set *w)
{
    if (s->listening || s->shut_write) return -EPIPE;
    if (!dest) return s->type == SOCK_DGRAM ? -ECONNREFUSED : -EPIPE;
    if (s->type != dest->type) return -EPROTOTYPE;
    if (dest->shut_read) return -EPIPE;
    if (s->type == SOCK_DGRAM && dest->peer && dest->peer != s->id) return -EPERM;
    if (s->type == SOCK_STREAM && !size) return 0;
    /* 受信側が FD を拒否した場合は、本文も FD もキューへ移さない。 */
    if (c->sending && !dest->passrights) return -EPERM;
    if (s->type != SOCK_STREAM && size > dest->rcvbuf) return -EMSGSIZE;
    unsigned room = dest->bytes < dest->rcvbuf ? dest->rcvbuf - dest->bytes : 0;
    if (dest->packets >= 256 || (size > room && (s->type != SOCK_STREAM || !room))) {
        if (s->type != SOCK_STREAM) remember_socket(&dest->waiters, s->id);
        return -EAGAIN;
    }
    if (size > room) size = room;
    struct packet *p = calloc(1, sizeof *p + size);
    if (!p) return -ENOMEM;
    p->source = *source;
    p->sender = who;
    if (dest->timestamp && clock_gettime(CLOCK_REALTIME, &p->received)) {
        free(p);
        return -EIO;
    }
    p->length = size;
    memcpy(p->data, data, size);
    if (dest->filter) {
        p->length = filtered_size(dest, p->data, size);
        if (!p->length) {
            free(p);
            return size;
        }
    }
    p->rights = c->sending;
    c->sending = NULL;
    bool was_empty = !dest->head;
    if (dest->tail) dest->tail->next = p;
    else dest->head = p;
    dest->tail = p;
    dest->bytes += p->length;
    ++dest->packets;
    if (was_empty || dest->wait_all) {
        dest->wait_all = false;
        wake_add_socket(w, dest->id);
    }
    return size;
}

static const char *netlink_class(int protocol)
{
    switch (protocol) {
    case LPRS_ROUTE: return "netlink_route_socket";
    case LPRS_KOBJECT_UEVENT: return "netlink_kobject_uevent_socket";
    default: return NULL;
    }
}

/* 外部ネットワークのないセッションの AF_NETLINK。ポートの名前空間と
 * マルチキャスト先はこの Supervisor 内で完結する。UNIX の bind 名は使わない。 */
static struct local_socket *netlink_port(struct unix_table *t, int protocol, uint32_t port)
{
    if (!port) return NULL;
    for (struct local_socket *s = t->sockets; s; s = s->next)
        if (s->protocol == protocol && s->local.port == port) return s;
    return NULL;
}

static int netlink_bind(struct unix_table *t, struct local_socket *s, int pid,
                        struct lprs_nl_address addr)
{
    if (s->local.port) {
        if (addr.port && s->local.port != addr.port) return -EINVAL;
        addr.port = s->local.port;
    } else if (!addr.port) {
        addr.port = pid;
        if (netlink_port(t, s->protocol, addr.port)) {
            addr.port = UINT32_MAX;
            while (addr.port && netlink_port(t, s->protocol, addr.port)) --addr.port;
            if (!addr.port) return -EADDRINUSE;
        }
    } else if (netlink_port(t, s->protocol, addr.port)) return -EADDRINUSE;
    s->local = addr;
    return 0;
}

static struct address netlink_address(struct lprs_nl_address addr)
{
    struct address name = {.length = sizeof addr};
    memcpy(name.bytes, &addr, sizeof addr);
    return name;
}

/* NetD が委譲されていないセッションには列挙対象の NIC、経路、
 * アドレスがない。変更要求を成功扱いにせず、ポート 0 から
 * 要求のシーケンス番号に対応する完了またはエラーを返す。 */
static int route_query(struct client *c, struct local_socket *s, unsigned size, struct wake_set *w)
{
    struct nl_header {
        uint32_t length;
        uint16_t type, flags;
        uint32_t seq, port;
    } request;
    enum {
        NL_REQUEST = 1, NL_MULTI = 2, NL_DUMP = 0x300, NL_ERROR = 2, NL_DONE = 3,
        GET_LINK = 18, GET_ADDR = 22, GET_ROUTE = 26, GET_NEIGH = 30,
        GET_RULE = 34, GET_QDISC = 38, GET_TFILTER = 46,
    };
    if (size < sizeof request) return -EINVAL;
    memcpy(&request, c->window->data, sizeof request);
    if (request.length <= sizeof request || request.length > size ||
        size > ((request.length + 3u) & ~3u) || !(request.flags & NL_REQUEST))
        return -EINVAL;
    int status = -EOPNOTSUPP;
    switch (request.type) {
    case GET_LINK: case GET_ADDR: case GET_ROUTE: case GET_NEIGH:
    case GET_RULE: case GET_QDISC: case GET_TFILTER:
        if ((request.flags & NL_DUMP) == NL_DUMP) status = 0;
        else if (request.type == GET_LINK) status = -ENODEV;
        break;
    }
    struct {
        struct nl_header header;
        int32_t status;
        struct nl_header original;
    } reply = {
        .header = {.length = status ? sizeof reply : sizeof reply.header + sizeof status,
                   .type = status ? NL_ERROR : NL_DONE, .flags = status ? 0x100 : NL_MULTI,
                   .seq = request.seq, .port = s->local.port},
        .status = status, .original = request,
    };
    struct address from = netlink_address((struct lprs_nl_address){.family = AF_NETLINK});
    int rc = send_packet(c, s, s, (struct owner){0}, &reply, reply.header.length, &from, w);
    return rc < 0 ? rc : (int)size;
}

static int netlink_operation(struct unix_table *t, struct client *c, struct local_socket *s,
                            const struct file_credentials *ids, struct unix_request q,
                            const struct address *name, struct unix_result *out,
                            struct wake_set *w)
{
    struct lprs_nl_address addr = s->destination;
    if (name->length) {
        if (name->length != sizeof addr) return -EINVAL;
        memcpy(&addr, name->bytes, sizeof addr);
        if (addr.family != AF_NETLINK) return -EAFNOSUPPORT;
        addr.pad = 0;
    }
    if (q.cmd == U_NAME) return output_address(c, out, netlink_address(s->local));
    if (q.cmd == U_PEER) return output_address(c, out, netlink_address(s->destination));
    if (q.cmd == U_BIND) {
        if (!name->length) return -EINVAL;
        return netlink_bind(t, s, c->pid, addr);
    }
    if (q.cmd == U_JOIN_GROUP || q.cmd == U_LEAVE_GROUP) {
        if (q.arg < 1 || q.arg > 32) return -EINVAL;
        unsigned bit = 1u << (q.arg - 1);
        if (q.cmd == U_JOIN_GROUP) s->local.groups |= bit;
        else s->local.groups &= ~bit;
        return 0;
    }

    /* グループ 1 はデバイス由来の通知専用。ユーザー送信では常に
     * 非ゼロのポートと、認証された呼出元の資格情報を付ける。 */
    if (s->protocol != LPRS_KOBJECT_UEVENT && (addr.port || addr.groups)) return -EPERM;
    if (addr.groups & 1) return -EPERM;
    if ((addr.groups || addr.port) && !may_use_capability(ids, LC_NET_ADMIN)) return -EPERM;
    if (!s->local.port) {
        int rc = netlink_bind(t, s, c->pid, s->local);
        if (rc) return rc;
    }
    if (q.cmd == U_CONNECT) {
        s->destination = addr;
        return 0;
    }
    if (c->sending) return -EOPNOTSUPP;
    if (q.length > s->sndbuf) return -EMSGSIZE;
    if (s->protocol == LPRS_ROUTE) {
        int rc = policy_check(ids->security.context, s->label,
                              netlink_class(s->protocol), "nlmsg_read");
        return rc ? rc : route_query(c, s, q.length, w);
    }
    if (!addr.port && !addr.groups) return -EOPNOTSUPP;
    struct owner sender = {c->pid, ids->user.real, ids->group.real};
    struct lprs_nl_address from = s->local;
    from.groups = addr.groups & -addr.groups;
    struct address source = netlink_address(from);
    int result = -ESRCH;
    for (struct local_socket *dest = t->sockets; dest; dest = dest->next) {
        if (!dest->local.port || dest->protocol != s->protocol) continue;
        bool direct = addr.port == dest->local.port;
        if (!direct && (s == dest || !(from.groups & dest->local.groups))) continue;
        int rc = policy_check(ids->security.context, dest->label,
                              "netlink_kobject_uevent_socket", "write");
        if (!rc) rc = send_packet(c, s, dest, sender, c->window->data, q.length, &source, w);
        if (direct || result < 0) result = rc;
    }
    return result;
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
        s->bytes < q.length && s->bytes < s->rcvbuf && s->packets < 256 &&
        !s->passcred && !s->passpidfd) {
        struct local_socket *peer = lookup(t, s->peer);
        struct packet *boundary = p;
        while (boundary && !boundary->rights) boundary = boundary->next;
        if (peer && !peer->shut_write && !boundary) {
            s->wait_all = true;
            return -EAGAIN;
        }
    }
    output_address(c, out, p->source);
    out->pid = p->sender.pid;
    out->uid = p->sender.uid;
    out->gid = p->sender.gid;
    out->passcred = s->passcred;
    out->passpidfd = s->passpidfd;
    if (s->timestamp) {
        /* 待ち行列に入れた後で有効になった場合も、MSG_PEEK で時刻を固定する。 */
        if (!p->received.tv_sec && !p->received.tv_nsec &&
            clock_gettime(CLOCK_REALTIME, &p->received)) return -EIO;
        out->timestamp = 1;
        out->seconds = p->received.tv_sec;
        out->usec = p->received.tv_nsec / 1000;
    }
    unsigned copied = 0;
    while (p) {
        size_t left = p->length - p->offset;
        size_t n = left < q.length - copied ? left : q.length - copied;
        memcpy(c->window->data + copied, p->data + p->offset, n);
        copied += n;
        out->count = count_rights(p->rights);
        if (s->type != SOCK_STREAM) out->length = left;
        if (q.arg & MSG_PEEK) {
            if (!p->rights && s->type == SOCK_STREAM && !s->passcred && !s->passpidfd &&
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
        if (s->type != SOCK_STREAM || copied == q.length || out->count || s->passcred || s->passpidfd) break;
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
        const char *kind = r->socket->netlink_type ? netlink_class(r->socket->protocol) :
                           r->socket->type == SOCK_DGRAM ?
                           "unix_dgram_socket" : "unix_stream_socket";
        int error = policy_check(receiver, r->socket->label, kind, "read");
        return error ? error : policy_check(receiver, r->socket->label, kind, "write");
    }
    default:
        return 0;
    }
}

static int socket_events(struct unix_table *t, struct client *c, const struct file_credentials *ids,
                         int id)
{
    struct local_socket *s = owned(c, id, false);
    if (!s) return -EBADF;
    if (s->netlink_type) {
        int error = policy_check(ids->security.context, s->label,
                                 netlink_class(s->protocol), "getattr");
        if (error) return error;
    }
    return events(t, s);
}

static int dispatch(struct unix_table *t, struct client *c, const struct file_credentials *ids, unsigned mask,
                    struct unix_request q, struct unix_result *out, struct ipc_inbox *box,
                    struct wake_set *w)
{
    struct owner who = {c->pid, ids->user.effective, ids->group.effective};
    if (q.op != LPRS_UNIX) return -EINVAL;
    if (q.cmd == U_POLL) {
        if (!c->window || !q.poll_ids[0]) return -EINVAL;
        int n = 0;
        while (n < UNIX_POLL_MAX && q.poll_ids[n]) {
            int ready = socket_events(t, c, ids, q.poll_ids[n]);
            out->revents[n++] = ready < 0 ? POLLERR : ready;
        }
        return n;
    }
    if (q.addrlen > 108 || q.length > UNIX_BYTES) return -EINVAL;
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
        collect_peers(t, w);
        wake_add_pid(w, c->pid);
        return 0;
    }
    if (!c->window) return -EINVAL;
    if (q.cmd == U_EVENTS) return socket_events(t, c, ids, q.id);
    if (q.cmd == U_NEW || q.cmd == U_PAIR || q.cmd == U_NETLINK) {
        bool netlink = q.cmd == U_NETLINK;
        int type = q.arg;
        if (netlink) {
            if (!netlink_class(q.id)) return -EPROTONOSUPPORT;
            if (type != SOCK_RAW && type != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
            q.arg = SOCK_DGRAM;
        }
        if (q.arg != SOCK_STREAM && q.arg != SOCK_SEQPACKET && q.arg != SOCK_DGRAM)
            return -ESOCKTNOSUPPORT;
        const char *label = ids->labels.sockcreate;
        if (!*label) {
            label = ids->security.context;
        }
        const char *kind = netlink ? netlink_class(q.id) :
                           q.arg == SOCK_DGRAM ? "unix_dgram_socket" : "unix_stream_socket";
        int error = policy_check(ids->security.context, label, kind, "create");
        if (error) {
            return error;
        }
        struct local_socket *a = create(t, q.arg, who, label);
        if (!a || acquire(c, a) < 0) { collect(t); return -ENOMEM; }
        strcpy(a->opener, ids->security.context);
        if (netlink) {
            a->netlink_type = type;
            a->protocol = q.id;
            a->local.family = a->destination.family = AF_NETLINK;
            a->passrights = false;
        }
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
        out->other = collect_peers(t, w);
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
    if (q.cmd == U_STAT || q.cmd == U_UNLINK || q.cmd == U_CHMOD) {
        return path_operation(t, &name, ids, q.cmd, q.arg, &out->uid, &out->gid);
    }
    struct binding **link = q.addrlen ? find_name(t, &name) : NULL;
    struct binding *b = link ? *link : NULL;
    struct local_socket *s = owned(c, q.id, false);
    if (!s) return -EBADF;
    if (s->netlink_type) {
        const char *permission;
        switch (q.cmd) {
        case U_BIND: permission = "bind"; break;
        case U_CONNECT: permission = "connect"; break;
        case U_SEND: permission = "write"; break;
        case U_RECV: permission = "read"; break;
        case U_INFO: permission = "getopt"; break;
        case U_NAME: case U_PEER: permission = "getattr"; break;
        default: permission = "setopt"; break;
        }
        int error = policy_check(ids->security.context, s->label,
                                 netlink_class(s->protocol), permission);
        if (error) return error;
        switch (q.cmd) {
        case U_BIND: case U_NAME: case U_PEER: case U_CONNECT: case U_SEND:
        case U_JOIN_GROUP: case U_LEAVE_GROUP:
            return netlink_operation(t, c, s, ids, q, &name, out, w);
        case U_ATTACH_FILTER: return set_filter(s, c->window->data, q.length);
        case U_DETACH_FILTER:
            if (!s->filter) return -ENOENT;
            free(s->filter);
            s->filter = NULL;
            s->instructions = 0;
            return 0;
        case U_PASSRIGHTS: case U_PASSPIDFD: return -ENOPROTOOPT;
        case U_ACCEPT: case U_LISTEN: case U_SHUT: return -EOPNOTSUPP;
        }
    }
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
        if (s->waiting < s->backlog) wake_waiters(w, s);
        return 0;
    case U_ACCEPT: return accept_socket(c, s, out, w);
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
        if (q.cmd == U_CONNECT) {
            if (!b) return -EINVAL;
            struct local_socket *dest = lookup(t, b->id);
            bool had_pending = dest && dest->pending;
            int rc = connect_socket(t, s, dest, who);
            if (!rc) {
                if (s->type != SOCK_DGRAM && !had_pending && dest->pending)
                    wake_add_socket(w, dest->id);
                else if (s->type == SOCK_DGRAM)
                    wake_add_socket(w, s->id);
            }
            return rc;
        }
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
        return send_packet(c, s, dest, who, c->window->data, q.length, &s->name, w);
    case U_RECV: {
        if (c->received) return -EBUSY;
        /* ストリームは空きがあれば部分送信できる。送信待ちを起こすのは
         * 満杯から書き込み可能に戻るときだけ。データグラムは長さに依存する。 */
        bool full = !has_room(s);
        int rc = receive_packet(t, c, s, q, out);
        if (rc >= 0 && !(q.arg & MSG_PEEK) && (rc || out->pid)) {
            s->wait_all = false;
            if (s->type != SOCK_STREAM) wake_waiters(w, s);
            else if (full && has_room(s)) wake_add_socket(w, s->peer);
        }
        return rc;
    }
    case U_NAME: return output_address(c, out, s->name);
    case U_PEER: return s->peer ? output_address(c, out, s->remote) : -ENOTCONN;
    case U_PASSCRED: s->passcred = !!q.arg; return 0;
    case U_PASSRIGHTS: s->passrights = !!q.arg; return 0;
    case U_PASSPIDFD: s->passpidfd = !!q.arg; return 0;
    case U_REUSEADDR: s->reuseaddr = !!q.arg; return 0;
    case U_TIMESTAMP: s->timestamp = !!q.arg; return 0;
    case U_SNDBUF:
        if (!s->netlink_type) return -ENOPROTOOPT;
        s->sndbuf = (unsigned)q.arg >= UNIX_BYTES / 2 ? UNIX_BYTES :
                    q.arg < 2304 ? 4608 : 2u * q.arg;
        return 0;
    case U_RCVBUFFORCE:
        if (!may_use_capability(ids, LC_NET_ADMIN)) return -EPERM;
        /* fall through */
    case U_RCVBUF: {
        /* Linux と同じく要求値を倍にし、共有窓の上限で抑える。 */
        unsigned prev = s->rcvbuf;
        s->rcvbuf = (unsigned)q.arg >= UNIX_BYTES / 2 ? UNIX_BYTES :
                    q.arg < 1152 ? 2304 : 2u * q.arg;
        if (s->rcvbuf > prev && !s->listening) {
            if (s->type == SOCK_STREAM) wake_add_socket(w, s->peer);
            else wake_waiters(w, s);
        }
        return 0;
    }
    case U_PEERSEC:
        if (!s->peer_label[0] || s->type == SOCK_DGRAM) {
            return -ENOPROTOOPT;
        }
        out->length = strlen(s->peer_label);
        memcpy(c->window->data, s->peer_label, out->length);
        return 0;
    case U_INFO:
        out->type = s->netlink_type ? s->netlink_type : s->type;
        out->listening = s->listening;
        out->passcred = s->passcred;
        out->passrights = s->passrights;
        out->passpidfd = s->passpidfd;
        out->reuseaddr = s->reuseaddr;
        out->rcvbuf = s->rcvbuf;
        out->sndbuf = s->sndbuf;
        out->groups = s->local.groups;
        out->timestamp = s->timestamp;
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
            wake_waiters(w, s);
            while (s->head) remove_packet(s);
            collect_peers(t, w);
        }
        wake_add_socket(w, s->id);
        if (s->peer) wake_add_socket(w, s->peer);
        return 0;
    default: return -EINVAL;
    }
}

/* 変更されたソケットの所有者プロセスと明示 PID を重複なく一度ずつ起こす。 */
static void flush_wakes(struct jobs *jobs, struct unix_table *t, const struct wake_set *w)
{
    if (w->all || w->sockets.overflow) {
        jobs_wake_unix(jobs, 0);
        return;
    }
    int pids[WAKE_MAX * 2];
    int n = 0;
    for (int i = 0; i < w->pid_count; ++i) {
        int pid = w->pids[i];
        bool dup = false;
        for (int j = 0; j < n; ++j)
            if (pids[j] == pid) { dup = true; break; }
        if (!dup && n < (int)(sizeof pids / sizeof *pids)) pids[n++] = pid;
    }
    for (int i = 0; i < w->sockets.count; ++i) {
        struct local_socket *s = lookup(t, w->sockets.ids[i]);
        if (!s) continue;
        for (struct reference *r = s->owners; r; r = r->sock_next) {
            int pid = r->pid;
            bool dup = false;
            for (int j = 0; j < n; ++j)
                if (pids[j] == pid) { dup = true; break; }
            if (dup) continue;
            if (n < (int)(sizeof pids / sizeof *pids)) pids[n++] = pid;
            else {
                jobs_wake_unix(jobs, 0);
                return;
            }
        }
    }
    for (int i = 0; i < n; ++i)
        jobs_wake_unix(jobs, pids[i]);
}

void unix_exit_wake(struct jobs *jobs, int pid)
{
    struct wake_set wakes = {0};
    if (unix_exit_peers(jobs->sockets, pid, &wakes))
        flush_wakes(jobs, jobs->sockets, &wakes);
}

void unix_request(struct jobs *jobs, int pid, const struct file_credentials *ids, unsigned mask,
                  struct ipc_inbox *box)
{
    struct unix_table **table = &jobs->sockets;
    struct unix_request q;
    memcpy(&q, box->delivery.message.data, sizeof q);
    if (!*table) *table = calloc(1, sizeof **table);
    struct client *c = *table ? client(*table, pid, true) : NULL;
    struct unix_result out = {0};
    struct wake_set wakes = {0};
    int rc = c ? dispatch(*table, c, ids, mask, q, &out, box, &wakes) : -ENOMEM;
    if (rc >= 0 && (q.cmd == U_BIND || q.cmd == U_UNLINK)) jobs_sync_names(jobs);
    out.result = q.cmd == U_WINDOW && rc >= 0 ? 0 : rc;
    struct pacha_message reply;
    ipc_message(&reply, &out, sizeof out);
    if (rc >= 0 && q.cmd == U_WINDOW)
        ipc_attach(&reply, rc, PACHA_R_READ | PACHA_R_WRITE);
    if (rc >= 0 && q.cmd == U_POP) {
        struct right *r = c->received;
        for (int i = 0; i < UNIX_RIGHT_CAPS; ++i)
            if (r->fd[i] >= 0) ipc_attach(&reply, r->fd[i], r->rights[i]);
    }
    int error = ipc_reply(box, &reply);
    if (rc < 0) return;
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
    flush_wakes(jobs, *table, &wakes);
}
