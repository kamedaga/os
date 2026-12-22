#include "policy.h"
#include "session_credentials.h"
#include "../../filed/include/filed/derive.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>

struct credentials *allocate_credentials(unsigned count)
{
    struct credentials *c = malloc(sizeof *c);
    if (!c) {
        return NULL;
    }

    c->memory = credential_memory(count, &c->ids);
    if (c->memory < 0) {
        free(c);

        return NULL;
    }

    c->refs = 1;
    c->registration = 0;

    return c;
}

struct credentials *initial_credentials(const struct lprs_start *start)
{
    struct credentials *c = allocate_credentials(0);
    if (!c) {
        return NULL;
    }

    if (!memchr(start->security.context, 0, FILE_CONTEXT_BYTES) ||
        !memchr(start->security.fscreate, 0, FILE_CONTEXT_BYTES)) {
        release_credentials(c);
        return NULL;
    }

    unsigned u = start->uid;
    unsigned g = start->gid;

    *c->ids = (struct file_credentials){
        .security = start->security,
        .user = {u, u, u, u},
        .group = {g, g, g, g},
        .caps =
            {
                .bounding = start->bounding,
                .permitted = start->permitted,
                .effective = start->effective,
            },
    };

    if (!c->ids->security.context[0]) {
        strcpy(c->ids->security.context, "system_u:system_r:workload_t");
    }
    strcpy(c->ids->labels.previous, c->ids->security.context);

    return c;
}

struct credentials *retain_credentials(struct credentials *c)
{
    ++c->refs;

    return c;
}

void release_credentials(struct credentials *c)
{
    if (!c) {
        return;
    }

    --c->refs;
    if (c->refs != 0) {
        return;
    }

    /* fork と clone で同じ登録を参照する間は失効させない。 */
    if (c->registration) {
        int error = file_revoke(LPRS_FILES, c->registration);
        if (error && error != -ENOENT) {
            _Exit(126);
        }
    }

    credential_unmap(c->ids, c->ids->count);
    pacha_sys_fd_close(c->memory);
    free(c);
}

int file_connection(struct credentials *c)
{
    return file_issue(LPRS_FILES, c->memory, c->ids->count, FILE_DERIVE, &c->registration);
}

bool can_signal(const struct file_credentials *from, const struct file_credentials *to)
{
    if (may_use_capability(from, LC_KILL)) {
        return true;
    }

    unsigned real = from->user.real;
    unsigned effective = from->user.effective;

    if (real == to->user.real || real == to->user.saved) {
        return true;
    }

    return effective == to->user.real || effective == to->user.saved;
}

bool in_group(const struct file_credentials *ids, unsigned gid)
{
    if (ids->group.fs == gid) {
        return true;
    }

    for (unsigned i = 0; i < ids->count; ++i) {
        if (ids->groups[i] == gid) {
            return true;
        }
    }

    return false;
}

bool can_open(const struct file_credentials *ids, unsigned uid, unsigned gid, int mode,
              int flags)
{
    if (may_use_capability(ids, LC_DAC_OVERRIDE)) {
        return true;
    }

    /* 所有者に一致したら、グループやその他の許可は参照しない。 */
    if (ids->user.fs == uid) {
        mode >>= 6;
    } else if (in_group(ids, gid)) {
        mode >>= 3;
    }

    switch (flags & O_ACCMODE) {
    case O_RDONLY:
        return (mode & 4) || may_use_capability(ids, LC_DAC_READ_SEARCH);

    case O_WRONLY:
        return mode & 2;

    default:
        return (mode & 6) == 6;
    }
}

static bool holds_id(struct file_ids id, uint32_t value)
{
    return value == id.real || value == id.effective || value == id.saved;
}

/* UID と GID で共通の規則。許可の判定には常に変更前の値を使う。 */
static int change_ids(struct file_ids *id, const struct lprs_change *request, bool privileged)
{
    const unsigned keep = UINT32_MAX;
    const unsigned first = request->args[0];
    const struct file_ids old = *id;

    switch (request->syscall) {
    case SYS_setfsuid:
    case SYS_setfsgid:
        if (first != keep && (privileged || holds_id(old, first))) {
            id->fs = first;
        }

        return 0;

    case SYS_setuid:
    case SYS_setgid:
        if (first == keep) {
            return -EINVAL;
        }

        if (!privileged && first != old.real && first != old.saved) {
            return -EPERM;
        }

        if (privileged) {
            id->real = first;
            id->saved = first;
        }

        id->effective = first;
        break;

    case SYS_setreuid:
    case SYS_setregid: {
        unsigned real = first;
        unsigned effective = request->args[1];
        if (!privileged) {
            if (real != keep && real != old.real && real != old.effective) {
                return -EPERM;
            }

            if (effective != keep && !holds_id(old, effective)) {
                return -EPERM;
            }
        }

        if (real != keep) {
            id->real = real;
        }

        if (effective != keep) {
            id->effective = effective;
        }

        if (real != keep || (effective != keep && effective != old.real)) {
            id->saved = id->effective;
        }

        break;
    }

    case SYS_setresuid:
    case SYS_setresgid: {
        unsigned real = first;
        unsigned effective = request->args[1];
        unsigned saved = request->args[2];
        if (!privileged) {
            if (real != keep && !holds_id(old, real)) {
                return -EPERM;
            }

            if (effective != keep && !holds_id(old, effective)) {
                return -EPERM;
            }

            if (saved != keep && !holds_id(old, saved)) {
                return -EPERM;
            }
        }

        if (real != keep) {
            id->real = real;
        }

        if (effective != keep) {
            id->effective = effective;
        }

        if (saved != keep) {
            id->saved = saved;
        }

        break;
    }

    default:
        return -EINVAL;
    }

    id->fs = id->effective;

    return 0;
}

static int update_header(struct file_credentials *next, const struct lprs_change *r)
{
    switch (r->syscall) {
    case SYS_setgid:
    case SYS_setregid:
    case SYS_setresgid:
    case SYS_setfsgid:
        return change_ids(&next->group, r, may_use_capability(next, LC_SETGID));

    case SYS_setuid:
    case SYS_setreuid:
    case SYS_setresuid:
    case SYS_setfsuid: {
        struct file_ids old = next->user;
        int rc = change_ids(&next->user, r, may_use_capability(next, LC_SETUID));
        if (!rc) {
            capabilities_after_uid(&next->caps, old, next->user, r->syscall == SYS_setfsuid);
        }

        return rc;
    }

    case SYS_capset:
        return set_capabilities(next, r->args[0], r->args[1], r->args[2]);

    case SYS_prctl:
        return capability_control(next, r->args);

    case SYS_execve: {
        /* 新しい権限を受け取れるのは交換後の Task だけ。 */
        uint64_t previous = next->caps.permitted;
        credentials_after_exec(next);
        if (next->caps.permitted & ~previous) {
            return -EPERM;
        }

        return 0;
    }

    case SYS_setgroups:
        if (!may_use_capability(next, LC_SETGID)) {
            return -EPERM;
        }

        if (r->args[0] > FILE_GROUPS_MAX) {
            return -EINVAL;
        }

        next->count = r->args[0];

        return 0;

    default:
        return -EINVAL;
    }
}

static int compare_group(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a;
    unsigned y = *(const unsigned *)b;

    return (x > y) - (x < y);
}

static int copy_groups(struct file_credentials *next, int fd)
{
    if (!next->count) {
        return 0;
    }

    const struct file_credentials *input = credential_view(fd, next->count);
    if (!input) {
        return -EINVAL;
    }

    memcpy(next->groups, input->groups, next->count * sizeof(uint32_t));
    credential_unmap(input, next->count);
    for (unsigned i = 0; i < next->count; ++i) {
        if (next->groups[i] == UINT32_MAX) {
            return -EINVAL;
        }
    }

    qsort(next->groups, next->count, sizeof(uint32_t), compare_group);

    return 0;
}

static int answer(struct ipc_inbox *box, int result, const struct credentials *c, int port)
{
    struct lprs_identity reply = {result, c ? c->ids->count : 0};
    struct pacha_message msg;
    ipc_message(&msg, &reply, sizeof reply);
    if (c) {
        ipc_attach(&msg, c->memory, PACHA_R_READ);
    }

    if (port >= 0) {
        ipc_attach(&msg, port, PACHA_R_CALL);
    }

    return ipc_reply(box, &msg);
}

void query_credentials(const struct credentials *c, struct ipc_inbox *box)
{
    answer(box, c ? 0 : -ESRCH, c, -1);
}

/* 照会、変更なし、拒否の場合は新しい記録を発行しない。
 * setgroups は件数が同じでも配列の中身が変わり得る。 */
static int prepare_credentials(const struct file_credentials *old,
                               const struct lprs_change *request, int input_fd,
                               bool threaded, struct credentials **out)
{
    struct file_credentials header = *old;
    int result;
    if (request->op == LPRS_SET_ATTRIBUTE) {
        result = policy_attribute(&header, request->attribute, input_fd, threaded);
    } else {
        result = update_header(&header, request);
    }
    if (result) {
        return result;
    }

    bool replace_groups = request->op == LPRS_CREDENTIALS && request->syscall == SYS_setgroups;
    if (!replace_groups && !memcmp(old, &header, sizeof header)) {
        return 0;
    }

    struct credentials *next = allocate_credentials(header.count);
    if (!next) {
        return -ENOMEM;
    }

    *next->ids = header;
    if (replace_groups) {
        result = copy_groups(next->ids, input_fd);
        if (result) {
            release_credentials(next);

            return result;
        }
    } else {
        memcpy(next->ids->groups, old->groups, old->count * sizeof(uint32_t));
    }

    *out = next;

    return 0;
}

void change_credentials(struct credentials **slot, unsigned *mask, bool has_files, bool threaded,
                        struct ipc_inbox *box)
{
    const struct pacha_message *message = &box->delivery.message;

    struct lprs_change request;
    memcpy(&request, message->data, sizeof request);

    bool has_input = request.op == LPRS_SET_ATTRIBUTE ||
                     (request.syscall == SYS_setgroups && request.args[0] != 0);
    if (message->count != (has_input ? 1 : 0) ||
        (has_input && message->rights[0] != PACHA_R_READ)) {
        answer(box, -EINVAL, NULL, -1);
        return;
    }

    /* umask はプロセスで共有し、スレッドの資格情報には含めない。 */
    if (request.op == LPRS_CREDENTIALS && request.syscall == SYS_umask) {
        int error = answer(box, *mask, NULL, -1);
        if (!error) {
            *mask = request.args[0] & 0777;
        }

        return;
    }

    struct credentials *next = NULL;
    int input_fd = has_input ? message->fd[0] : -1;
    int result = prepare_credentials((*slot)->ids, &request, input_fd, threaded, &next);
    if (!next) {
        answer(box, result, NULL, -1);
        return;
    }

    int port = -1;
    if (has_files) {
        port = file_connection(next);
        if (port < 0) {
            release_credentials(next);
            answer(box, port, NULL, -1);
            return;
        }
    }

    /* 返信が届いた時点で確定する。途中で呼出元が消えたら旧記録を残す。 */
    int error = answer(box, 0, next, port);
    if (port >= 0) {
        pacha_sys_fd_close(port);
    }

    if (error) {
        release_credentials(next);
        return;
    }

    release_credentials(*slot);
    *slot = next;
}
