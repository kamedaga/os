#include "session_credentials.h"
#include "../../filed/include/filed/derive.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/syscall.h>

struct file_credentials initial_credentials(const struct lprs_start *start)
{
    unsigned u = start->uid, g = start->gid;
    return (struct file_credentials){.user = {u,u,u,u}, .group = {g,g,g,g}, .mask = 0022};
}

int file_connection(const struct file_credentials *ids)
{
    return file_derive(LPRS_FILES, ids);
}

bool can_signal(const struct file_credentials *from, const struct file_credentials *to)
{
    struct file_ids a = from->user, b = to->user;
    return !a.effective || a.real == b.real || a.real == b.saved ||
           a.effective == b.real || a.effective == b.saved;
}

bool can_open(const struct file_credentials *ids, unsigned uid, unsigned gid, int mode, int flags)
{
    if (!ids->user.fs) return true;
    bool member = ids->group.fs == gid;
    for (unsigned i = 0; i < ids->count; ++i) member |= ids->groups[i] == gid;
    unsigned bits = mode >> (ids->user.fs == uid ? 6 : member ? 3 : 0);
    unsigned needed = (flags & O_ACCMODE) == O_RDONLY ? 4 : (flags & O_ACCMODE) == O_WRONLY ? 2 : 6;
    return (bits & needed) == needed;
}

static bool held(struct file_ids id, uint32_t value)
{
    return value == id.real || value == id.effective || value == id.saved;
}

/* UID と GID は同じ遷移規則を使う。権限判定は変更前の実効 UID で行う。
 * setreuid の保存 ID 更新規則は setresuid とは異なる。 */
static int update(struct file_credentials *ids, const struct lprs_change *req)
{
    bool root = ids->user.effective == 0;
    const unsigned *args = req->args;
    unsigned a = args[0], b = args[1], c = args[2];
    struct file_ids *id = &ids->user;
    switch (req->syscall) {
    case SYS_umask: ids->mask = a & 0777; return 0;
    case SYS_setgroups:
        if (!root) return -EPERM;
        if (a > FILE_GROUPS) return -EINVAL;
        for (unsigned i = 0; i < a; ++i)
            if (args[1+i] == UINT32_MAX) return -EINVAL;
        ids->count = a;
        memcpy(ids->groups, args + 1, a * sizeof(unsigned));
        return 0;
    case SYS_setgid: case SYS_setregid: case SYS_setresgid: case SYS_setfsgid:
        id = &ids->group;
    }
    const unsigned keep = UINT32_MAX;
    switch (req->syscall) {
    case SYS_setfsuid: case SYS_setfsgid:
        if (a != keep && (root || held(*id, a))) id->fs = a;
        return 0;
    case SYS_setuid: case SYS_setgid:
        if (a == keep) return -EINVAL;
        if (root) id->real = id->saved = a;
        else if (a != id->real && a != id->saved) return -EPERM;
        id->effective = a;
        break;
    case SYS_setreuid: case SYS_setregid:
        if (!root && a != keep && a != id->real && a != id->effective) return -EPERM;
        if (!root && b != keep && !held(*id, b)) return -EPERM;
        if (b != keep) id->effective = b;
        if (a != keep || (b != keep && b != id->real)) id->saved = id->effective;
        if (a != keep) id->real = a;
        break;
    case SYS_setresuid: case SYS_setresgid:
        for (int i = 0; i < 3; ++i)
            if (!root && args[i] != keep && !held(*id, args[i])) return -EPERM;
        if (a != keep) id->real = a;
        if (b != keep) id->effective = b;
        if (c != keep) id->saved = c;
        break;
    default: return -EINVAL;
    }
    id->fs = id->effective;
    return 0;
}

/* 新しい受付端を確保でき、かつ応答を渡せた場合にだけ変更を確定する。
 * 既に開いたファイルの端点は取得時の権限を保持する。 */
void change_credentials(struct file_credentials *current, struct ipc_inbox *box)
{
    struct lprs_change req;
    memcpy(&req, box->delivery.message.data, sizeof req);
    _Static_assert(sizeof(struct lprs_identity) <= PACHA_IPC_BYTES, "Credential reply too large");
    struct lprs_identity reply = {.credentials = *current};
    reply.result = update(&reply.credentials, &req);
    int fd = -1;
    if (!reply.result && memcmp(current, &reply.credentials, sizeof *current)) {
        fd = file_connection(&reply.credentials);
        if (fd < 0) reply.result = fd;
    }
    struct pacha_message response;
    ipc_message(&response, &reply, sizeof reply);
    if (fd >= 0) ipc_attach(&response, fd, PACHA_R_CALL);
    if (!ipc_reply(box, &response) && !reply.result) *current = reply.credentials;
    if (fd >= 0) pacha_sys_fd_close(fd);
}
