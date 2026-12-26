#include "terminal.h"
#include "policy.h"
#include "session_credentials.h"
#include "../../termd/include/termd/client_native.h"
#include "../../termd/include/termd/delegate.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

/* 各端末の信号、master の入出力、最後の close は別の通知元。
 * 記述用の端点には操作を送れず、fork/exec/SCM_RIGHTS 後の寿命だけを表す。 */
static int observe(struct jobs *j, int fd, unsigned conditions, uint64_t *event)
{
    if (j->tty_sequence == TTY_EVENT - 1) {
        return -EOVERFLOW;
    }
    *event = TTY_EVENT | ++j->tty_sequence;
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD,
        .fd = fd,
        .conditions = conditions,
        .cookie = *event,
    };
    return pacha_sys_wait_control(j->set, add) ? -ENOMEM : 0;
}

static void release_pair(struct terminal *tty)
{
    if (tty->notifications >= 0) {
        pacha_sys_fd_close(tty->notifications);
    }
    if (tty->master >= 0) {
        pacha_sys_fd_close(tty->master);
    }
    pacha_sys_fd_close(tty->slave);
    free(tty);
}

/* devpts の番号はこの Supervisor 内だけで有効。小さい空きから割り当て、
 * 古い入力記述が残る間は新しい端末と同じ番号にならないようにする。 */
static int add_pair(struct jobs *j, int master, int slave,
                    const struct file_credentials *ids, struct terminal **out)
{
    struct terminal *tty = calloc(1, sizeof *tty);
    if (!tty) {
        if (master >= 0) {
            pacha_sys_fd_close(master);
        }
        pacha_sys_fd_close(slave);
        return -ENOMEM;
    }
    tty->master = master;
    tty->slave = slave;
    tty->external_master = master < 0;
    tty->notifications = -1;
    tty->locked = master >= 0;
    tty->uid = ids->user.fs;
    tty->gid = ids->group.fs;
    tty->mode = 0620;

    int error = terminal_bind(tty);
    unsigned ready = PACHA_READABLE | PACHA_PEER_CLOSED;
    if (!error) {
        error = observe(j, tty->notifications, ready, &tty->signal_event);
    }
    if (!error && master >= 0) {
        error = observe(j, master, ready, &tty->master_event);
    }
    if (error) {
        release_pair(tty);
        return error;
    }

    struct terminal **link = &j->terminals;
    while (*link && (*link)->number == tty->number) {
        ++tty->number;
        link = &(*link)->next;
    }
    tty->next = *link;
    *link = tty;
    *out = tty;
    return 0;
}

int pty_initial(struct jobs *j, const struct file_credentials *ids)
{
    /* Desktop が開いた最初の slave は Supervisor と同じ寿命。 */
    struct tty_file *file = calloc(1, sizeof *file);
    if (!file) {
        return -ENOMEM;
    }
    int error = add_pair(j, -1, 0, ids, &file->tty);
    if (error) {
        free(file);
        return error;
    }
    file->access = O_RDWR;
    file->lease = -1;
    file->tty->sid = 1;
    file->tty->foreground = 1;
    file->tty->slave_opens = 1;
    j->standard_tty = file;
    return 0;
}

struct terminal *pty_controlling(struct jobs *j, int sid)
{
    for (struct terminal *tty = j->terminals; tty; tty = tty->next) {
        if (sid > 0 && tty->sid == sid) {
            return tty;
        }
    }
    return NULL;
}

struct tty_file *pty_file(struct jobs *j, const uint64_t key[2])
{
    if (!key[0] && !key[1]) {
        return j->standard_tty;
    }
    for (struct terminal *tty = j->terminals; tty; tty = tty->next) {
        for (struct tty_file *file = tty->files; file; file = file->next) {
            if (!memcmp(file->key, key, sizeof file->key)) {
                return file;
            }
        }
    }
    return NULL;
}

bool pty_has_master(const struct terminal *tty)
{
    /* master を閉じると既存の slave 記述を残して devpts からは消える。
     * 対話起動時の master は最初から外部の Desktop 側にある。 */
    return tty->notifications >= 0 && (tty->master >= 0 || tty->external_master);
}

int pty_next(struct jobs *j, int start)
{
    for (struct terminal *tty = j->terminals; tty; tty = tty->next) {
        if (!lprs_is_vt(tty->number) && tty->number >= start && pty_has_master(tty)) {
            return tty->number;
        }
    }
    return -ENOENT;
}

struct terminal *pty_path(struct jobs *j, int sid, int number)
{
    if (number == LPRS_PTY_CTTY) {
        return pty_controlling(j, sid);
    }
    for (struct terminal *tty = j->terminals; tty; tty = tty->next) {
        if (tty->number == number && pty_has_master(tty)) {
            return tty;
        }
    }
    return NULL;
}

static int open_master(struct jobs *j, const struct file_credentials *ids, struct terminal **out)
{
    if (!j->ptmx) {
        return -ENODEV;
    }
    int error = policy_check(ids->security.context, TERM_SLAVE_CONTEXT, "chr_file", "open");
    if (error) {
        return error;
    }
    int pair[2];
    error = term_open(LPRS_PTMX, pair);
    if (error) {
        return error;
    }
    return add_pair(j, pair[0], pair[1], ids, out);
}

static int open_slave(struct jobs *j, const struct file_credentials *ids,
                      int sid, const struct lprs_tty *r, struct terminal **out)
{
    bool controlling = r->number == LPRS_PTY_CTTY;
    struct terminal *tty = pty_path(j, sid, r->number);
    if (!tty && lprs_is_vt(r->number) && j->standard_tty && j->ptmx) {
        /* termd の独立した組を最初の open で確保する。master は Supervisor
         * が保持し、最後の slave の close で組ごと解放する。 */
        if (r->key[0] || r->key[1]) return -EBADF;
        const struct vt_attributes *attr = &j->consoles[r->number - LPRS_VT_BASE - 1];
        if (!can_open(ids, attr->uid, attr->gid, attr->mode, r->target)) return -EACCES;
        int rc = open_master(j, ids, &tty);
        if (rc) return rc;
        struct terminal **slot = &j->terminals;
        while (*slot != tty) slot = &(*slot)->next;
        *slot = tty->next;
        while (*slot && (*slot)->number < r->number) slot = &(*slot)->next;
        tty->next = *slot;
        *slot = tty;
        tty->number = r->number;
        tty->uid = attr->uid;
        tty->gid = attr->gid;
        tty->mode = attr->mode;
        tty->locked = false;
    }
    if (!tty) {
        return controlling ? -ENXIO : -ENOENT;
    }
    if (r->key[0] || r->key[1]) {
        /* TIOCGPTPEER では指定された master と同じ組に限る。 */
        struct tty_file *master = pty_file(j, r->key);
        if (!master || !master->master || master->tty != tty) {
            return -EBADF;
        }
    }
    if (!controlling && !can_open(ids, tty->uid, tty->gid, tty->mode, r->target)) {
        return -EACCES;
    }
    if (tty->locked && !controlling) {
        return -EIO;
    }
    int error = terminal_access(tty, ids, "open");
    if (!error) {
        *out = tty;
    }
    return error;
}

static int create_lease(struct jobs *j, struct tty_file *file)
{
    struct pacha_value bytes = {sizeof file->key};
    if (pacha_sys_system_random(bytes, file->key, sizeof file->key) != sizeof file->key ||
        (!file->key[0] && !file->key[1])) {
        return -EIO;
    }
    struct pacha_pair pair;
    if (ipc_pair(1, PACHA_R_WAIT | PACHA_R_SEND, LPRS_TTY_HANDLE_RIGHTS, &pair)) {
        return -ENFILE;
    }
    int error = observe(j, pair.first, PACHA_PEER_CLOSED, &file->close_event);
    if (error) {
        pacha_sys_fd_close(pair.first);
        pacha_sys_fd_close(pair.second);
        return error;
    }
    file->lease = pair.first;
    return pair.second;
}

int pty_open(struct jobs *j, const struct file_credentials *ids, int sid,
             const struct lprs_tty *r, struct lprs_response *reply, struct pacha_message *msg)
{
    struct tty_file *file = calloc(1, sizeof *file);
    if (!file) {
        return -ENOMEM;
    }
    int client = create_lease(j, file);
    if (client < 0) {
        free(file);
        return client;
    }

    file->access = r->target & O_ACCMODE;
    file->master = r->number == LPRS_PTY_MASTER;
    int error = file->master ? open_master(j, ids, &file->tty)
                             : open_slave(j, ids, sid, r, &file->tty);
    if (error) {
        pacha_sys_fd_close(client);
        pacha_sys_fd_close(file->lease);
        free(file);
        return error;
    }

    struct terminal *tty = file->tty;
    file->next = tty->files;
    tty->files = file;
    if (!file->master) {
        ++tty->slave_opens;
        tty->last_slave_closed = false;
    }
    reply->status = tty->number;
    reply->first = file->key[0];
    reply->period = file->key[1];
    ipc_attach(msg, client, LPRS_TTY_HANDLE_RIGHTS);
    return 0;
}

/* 端末を解放する前にその端末の前景グループだけに配送する。 */
void tty_hangup(struct jobs *j, struct terminal *tty)
{
    if (tty->sid) {
        tty_signal_group(j, tty, SIGHUP);
        tty_signal_group(j, tty, SIGCONT);
        tty->sid = 0;
        tty->foreground = 0;
    }
}

static void close_file(struct jobs *j, struct terminal *tty, struct tty_file **link)
{
    struct tty_file *file = *link;
    *link = file->next;
    pacha_sys_fd_close(file->lease);
    if (file->master) {
        if (tty->master >= 0) {
            pacha_sys_fd_close(tty->master);
            tty->master = -1;
            tty_hangup(j, tty);
        }
    } else {
        /* Linux 側の slave は再 open のため保持する。最後の close 後、
         * バッファを読み切った master には EIO と POLLHUP を返す。 */
        --tty->slave_opens;
        tty->last_slave_closed = tty->slave_opens == 0;
    }
    free(file);
    tty_changed(j);
}

static void notify(struct jobs *j, struct terminal *tty, bool master)
{
    int *fd = master ? &tty->master : &tty->notifications;
    if (*fd < 0) {
        return;
    }
    uint64_t bits;
    int error = ipc_take(*fd, UINT64_MAX, 0, &bits);
    if (error == PACHA_CLOSED) {
        pacha_sys_fd_close(*fd);
        *fd = -1;
        tty_hangup(j, tty);
        tty_changed(j);
        return;
    }
    if (error) {
        return;
    }
    if (bits & 1) {
        tty_changed(j);
    }
    const int signals[] = {SIGINT, SIGQUIT, SIGTSTP, SIGHUP, SIGWINCH};
    for (unsigned i = 0; i < sizeof signals / sizeof *signals; ++i) {
        int sig = signals[i];
        if (bits & (UINT64_C(1) << sig)) {
            tty_signal_group(j, tty, sig);
        }
    }
}

void pty_event(struct jobs *j, uint64_t cookie)
{
    for (struct terminal **link = &j->terminals; *link; link = &(*link)->next) {
        struct terminal *tty = *link;
        if (cookie == tty->signal_event || cookie == tty->master_event) {
            notify(j, tty, cookie == tty->master_event);
            return;
        }
        for (struct tty_file **open = &tty->files; *open; open = &(*open)->next) {
            if ((*open)->close_event != cookie) {
                continue;
            }
            close_file(j, tty, open);
            if (!tty->files && !tty->slave_opens) {
                if (lprs_is_vt(tty->number))
                    j->consoles[tty->number - LPRS_VT_BASE - 1] =
                        (struct vt_attributes){tty->uid, tty->gid, tty->mode};
                *link = tty->next;
                release_pair(tty);
            }
            return;
        }
    }
}
