#include "terminal.h"
#include "session_credentials.h"
#include "policy.h"
#include "../../filed/include/filed/wire.h"
#include "../../termd/include/termd/client_native.h"
#include "../../termd/include/termd/delegate.h"
#include <pacha/capsule.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#include <string.h>

/* native libc も 0..2 を標準入出力として予約する。
 * PTY は監督側に残し、0 には入力を読めない診断端を置く。 */
int grant_stdio(struct capsule_spec *spec, bool terminal, bool linux_input)
{
    unsigned input = PACHA_R_READ;
    if (linux_input) {
        input |= PACHA_R_WAIT;
    }
    int source = terminal ? 1 : 0;
    int error = capsule_grant(spec, source, 0, terminal ? PACHA_R_WRITE : input);
    for (unsigned fd = 1; fd < 3 && !error; ++fd) {
        error = capsule_grant(spec, fd, fd, PACHA_R_WRITE);
    }
    return error;
}

int terminal_access(const struct terminal *tty, const struct file_credentials *ids,
                    const char *permission)
{
    if (tty->notifications < 0) {
        return -ENOTTY;
    }
    return policy_check(ids->security.context, tty->label, "chr_file", permission);
}

static int check_path(const struct terminal *tty, const struct file_credentials *ids,
                      unsigned mask, bool real)
{
    if (mask & ~(R_OK | W_OK | X_OK)) {
        return -EINVAL;
    }
    if (!can_access(ids, tty->uid, tty->gid, tty->mode, mask, real)) {
        return -EACCES;
    }
    int error = 0;
    if (mask & R_OK) {
        error = terminal_access(tty, ids, "read");
    }
    if (!error && (mask & W_OK)) {
        error = terminal_access(tty, ids, "write");
    }
    if (!error && (mask & X_OK)) {
        error = terminal_access(tty, ids, "execute");
    }
    return error;
}

/* slave の属性は fork した全プロセスで共有する。所有者を変更しても、
 * 既に渡した FD の入出力権と制御端末を持つセッションは変えない。 */
int terminal_metadata(struct terminal *tty, const struct file_credentials *ids,
                      const struct lprs_tty *r, struct lprs_response *reply)
{
    if (r->op == LPRS_TTY_ACCESS) {
        return check_path(tty, ids, r->target, r->value);
    }
    bool query = r->op == LPRS_TTY_STAT;
    int error = terminal_access(tty, ids, query ? "getattr" : "setattr");
    if (error) {
        return error;
    }
    if (query) {
        reply->uid = tty->uid;
        reply->gid = tty->gid;
        reply->status = tty->mode;
        return 0;
    }

    bool owner = ids->user.fs == tty->uid;
    if (r->op == LPRS_TTY_CHMOD) {
        if (!owner && !may_use_capability(ids, LC_FOWNER)) {
            return -EPERM;
        }
        tty->mode = r->target & 0777;
        return 0;
    }

    unsigned uid = r->target == -1 ? tty->uid : (unsigned)r->target;
    unsigned gid = r->value == -1 ? tty->gid : (unsigned)r->value;
    bool change_owner = uid != tty->uid;
    bool outside_group = gid != tty->gid && !in_group(ids, gid);
    if ((!owner || change_owner || outside_group) && !may_use_capability(ids, LC_CHOWN)) {
        return -EPERM;
    }
    tty->uid = uid;
    tty->gid = gid;
    return 0;
}

/* 背景出力の可否を決めるための内部照会。利用者に ioctl 権限や
 * termios の内容を渡さず、監督側だけで TOSTOP を確認する。 */
int terminal_stops_output(const struct terminal *tty)
{
    unsigned settings[9];
    int error = term_ioctl(tty->slave, TCGETS, settings);
    if (error) {
        return error;
    }
    return !!(settings[3] & TOSTOP);
}

/* devpts 番号と slave の公開状態は Supervisor ごとに独立する。
 * kobox2 内での実際の端末番号は Linux プロセスに公開しない。 */
static int master_ioctl(struct tty_file *file, const struct lprs_tty_io *r,
                        struct term_reply *reply)
{
    if (!file->master) {
        return -ENOTTY;
    }
    if (r->size != sizeof(int)) {
        return -EINVAL;
    }
    int value;
    if (r->command == TIOCSPTLCK) {
        memcpy(&value, r->data, sizeof value);
        file->tty->locked = value != 0;
        return 0;
    }
    value = r->command == TIOCGPTN ? file->tty->number : file->tty->locked;
    memcpy(reply->data, &value, sizeof value);
    return 0;
}

/* 資格情報は要求元のスレッドから取得する。BIND や OPEN は
 * 端末の管理操作なので転送せず、入出力方向も記述ごとに照合する。 */
int terminal_request(struct tty_file *file, const struct file_credentials *ids,
                     const struct lprs_tty_io *r, struct term_reply *reply)
{
    if (r->size > sizeof r->data) {
        return -EINVAL;
    }
    unsigned op = r->operation & ~LPRS_TERMINAL;
    const char *permission;
    switch (op) {
    case TERM_READ:
        if (file->access == O_WRONLY) {
            return -EBADF;
        }
        permission = "read";
        break;
    case TERM_WRITE:
        if (file->access == O_RDONLY) {
            return -EBADF;
        }
        permission = "write";
        break;
    case TERM_IOCTL:
        permission = "ioctl";
        break;
    case TERM_POLL:
        permission = "getattr";
        break;
    default:
        return -EINVAL;
    }

    struct terminal *tty = file->tty;
    int error = terminal_access(tty, ids, permission);
    if (error) {
        return error;
    }
    if (op == TERM_IOCTL && (r->command == TIOCGPTN || r->command == TIOCSPTLCK ||
                             r->command == TIOCGPTLCK)) {
        return master_ioctl(file, r, reply);
    }
    int port = file->master ? tty->master : tty->slave;
    struct term_request request = {.operation = op, .command = r->command, .size = r->size};
    memcpy(request.data, r->data, r->size);
    int result = term_exchange(port, &request, reply, NULL);
    if (file->master && tty->last_slave_closed) {
        if (op == TERM_READ && result == -EAGAIN) {
            return -EIO;
        }
        if (op == TERM_POLL && result >= 0) {
            result |= POLLHUP;
        }
    }
    return result;
}

int terminal_bind(struct terminal *tty)
{
    struct pacha_pair pair;
    int rc = ipc_pair(1, LPRS_PORT_RIGHTS, PACHA_R_TRANSFER | PACHA_R_SEND, &pair);
    if (rc) {
        return rc;
    }
    tty->notifications = pair.first;
    struct term_request req = {.operation = TERM_BIND};
    struct pacha_message m;
    ipc_message(&m, &req, sizeof req);
    ipc_attach(&m, pair.second, PACHA_R_SEND);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct term_reply), 0, PACHA_FOREVER};
    rc = ipc_call(tty->slave, &m, limit, &box);
    pacha_sys_fd_close(pair.second);
    if (!rc && box.delivery.message.size != sizeof(struct term_reply)) {
        rc = PACHA_INVALID;
    }
    if (!rc) {
        struct term_reply reply;
        memcpy(&reply, box.delivery.message.data, sizeof reply);
        rc = reply.result;
        if (!rc && memcmp(reply.data, TERM_SLAVE_CONTEXT, sizeof TERM_SLAVE_CONTEXT)) {
            rc = -EPROTO;
        }
    }
    ipc_release(&box);
    if (rc) {
        return rc;
    }
    strcpy(tty->label, TERM_SLAVE_CONTEXT);
    return 0;
}

/* 一つの slave につき BIND は一度だけ。全スレッドの操作は同じ
 * イベントループを通るため、ラベル変更中に別の操作は割り込まない。 */
static int relabel(struct terminal *tty, const struct file_credentials *ids, const char *text)
{
    uint32_t before;
    int error = policy_sequence(&before);
    if (error) {
        return error;
    }
    char next[FILE_CONTEXT_BYTES];
    error = policy_context(text, next);
    if (error) {
        return error;
    }

    error = terminal_access(tty, ids, "relabelfrom");
    if (error) {
        return error;
    }
    error = policy_check(ids->security.context, next, "chr_file", "relabelto");
    if (error) {
        return error;
    }
    error = policy_check(next, "system_u:object_r:devpts_t", "filesystem", "associate");
    if (error) {
        return error;
    }
    /* 異なる世代にまたがる三つの許可を合成しない。 */
    uint32_t after;
    error = policy_sequence(&after);
    if (error) {
        return error;
    }
    if (before != after) {
        return -EAGAIN;
    }
    strcpy(tty->label, next);
    return 0;
}

int terminal_label(struct terminal *tty, const struct file_credentials *ids,
                   bool set, const struct pacha_message *msg)
{
    if (msg->count != 1 || msg->rights[0] != (PACHA_R_READ | PACHA_R_WRITE)) {
        return -EINVAL;
    }
    if (tty->notifications < 0) {
        return -ENOTTY;
    }
    char *window = (char *)file_map_window(msg->fd[0], 4096);
    if (!window) {
        return -EFAULT;
    }

    int error;
    if (set) {
        char text[FILE_CONTEXT_BYTES];
        memcpy(text, window, sizeof text);
        error = relabel(tty, ids, text);
    } else {
        error = terminal_access(tty, ids, "getattr");
        if (!error) {
            strcpy(window, tty->label);
        }
    }
    file_unmap_window(window, 4096);
    return error;
}
