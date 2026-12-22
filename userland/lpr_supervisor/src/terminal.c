#include "terminal.h"
#include "session_credentials.h"
#include "policy.h"
#include "../../filed/include/filed/wire.h"
#include "../../termd/include/termd/client_native.h"
#include "../../termd/include/termd/delegate.h"
#include <pacha/capsule.h>
#include <errno.h>
#include <termios.h>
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

int terminal_access(const struct jobs *j, const struct file_credentials *ids,
                    const char *permission)
{
    if (j->terminal < 0) {
        return -ENOTTY;
    }
    return policy_check(ids->security.context, j->terminal_label, "chr_file", permission);
}

/* slave の属性は fork した全プロセスで共有する。所有者を変更しても、
 * 既に渡した FD の入出力権と制御端末を持つセッションは変えない。 */
int terminal_metadata(struct jobs *j, const struct file_credentials *ids,
                      struct lprs_request request, struct lprs_response *reply)
{
    bool query = request.op == LPRS_TTY_STAT;
    int error = terminal_access(j, ids, query ? "getattr" : "setattr");
    if (error) {
        return error;
    }
    if (query) {
        reply->uid = j->terminal_uid;
        reply->gid = j->terminal_gid;
        reply->status = j->terminal_mode;
        return 0;
    }

    bool owner = ids->user.fs == j->terminal_uid;
    if (request.op == LPRS_TTY_CHMOD) {
        if (!owner && !may_use_capability(ids, LC_FOWNER)) {
            return -EPERM;
        }
        j->terminal_mode = request.target & 0777;
        return 0;
    }

    unsigned uid = request.target == -1 ? j->terminal_uid : (unsigned)request.target;
    unsigned gid = request.value == -1 ? j->terminal_gid : (unsigned)request.value;
    bool change_owner = uid != j->terminal_uid;
    bool outside_group = gid != j->terminal_gid && !in_group(ids, gid);
    if ((!owner || change_owner || outside_group) && !may_use_capability(ids, LC_CHOWN)) {
        return -EPERM;
    }
    j->terminal_uid = uid;
    j->terminal_gid = gid;
    return 0;
}

/* 背景出力の可否を決めるための内部照会。利用者に ioctl 権限や
 * termios の内容を渡さず、監督側だけで TOSTOP を確認する。 */
int terminal_stops_output(void)
{
    unsigned settings[9];
    int error = term_ioctl(0, TCGETS, settings);
    if (error) {
        return error;
    }
    return !!(settings[3] & TOSTOP);
}

/* 要求の送信端から決まったスレッドの資格情報で毎回検査する。
 * BIND や OPEN は端末の管理操作なので転送しない。 */
int terminal_request(struct jobs *j, const struct file_credentials *ids,
                     struct term_request *request, struct term_reply *reply)
{
    if (j->terminal < 0) {
        return -ENOTTY;
    }
    if (request->size > sizeof request->data) {
        return -EINVAL;
    }

    request->operation &= ~LPRS_TERMINAL;
    const char *permission;
    switch (request->operation) {
    case TERM_READ:
        permission = "read";
        break;
    case TERM_WRITE:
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

    int error = terminal_access(j, ids, permission);
    if (error) {
        return error;
    }
    return term_exchange(0, request, reply, NULL);
}

int terminal_bind(struct jobs *j)
{
    struct pacha_pair pair;
    int rc = ipc_pair(16, LPRS_PORT_RIGHTS, PACHA_R_TRANSFER | PACHA_R_SEND, &pair);
    if (rc) {
        return rc;
    }
    j->terminal = pair.first;
    struct term_request req = {.operation = TERM_BIND};
    struct pacha_message m;
    ipc_message(&m, &req, sizeof req);
    ipc_attach(&m, pair.second, PACHA_R_SEND);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct term_reply), 0, PACHA_FOREVER};
    rc = ipc_call(0, &m, limit, &box);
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
    strcpy(j->terminal_label, TERM_SLAVE_CONTEXT);
    j->foreground = 1;
    return 0;
}

/* 一つの slave につき BIND は一度だけ。全スレッドの操作は同じ
 * イベントループを通るため、ラベル変更中に別の操作は割り込まない。 */
static int relabel(struct jobs *j, const struct file_credentials *ids, const char *text)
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

    error = terminal_access(j, ids, "relabelfrom");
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
    strcpy(j->terminal_label, next);
    return 0;
}

int terminal_label(struct jobs *j, const struct file_credentials *ids,
                   struct lprs_request request, const struct pacha_message *msg)
{
    if (msg->count != 1 || msg->rights[0] != (PACHA_R_READ | PACHA_R_WRITE)) {
        return -EINVAL;
    }
    if (j->terminal < 0) {
        return -ENOTTY;
    }
    char *window = (char *)file_map_window(msg->fd[0], 4096);
    if (!window) {
        return -EFAULT;
    }

    int error;
    if (request.target) {
        char text[FILE_CONTEXT_BYTES];
        memcpy(text, window, sizeof text);
        error = relabel(j, ids, text);
    } else {
        error = terminal_access(j, ids, "getattr");
        if (!error) {
            strcpy(window, j->terminal_label);
        }
    }
    file_unmap_window(window, 4096);
    return error;
}
