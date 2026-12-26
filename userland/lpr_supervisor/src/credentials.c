#define _GNU_SOURCE
#include "policy.h"
#include "session_credentials.h"
#include "../../filed/include/filed/derive.h"
#include <errno.h>
#include <sched.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

struct credentials *allocate_credentials(unsigned count)
{
    struct credentials *c = malloc(sizeof *c);
    if (!c) {
        return NULL;
    }

    c->snapshot = calloc(1, sizeof *c->snapshot);
    if (!c->snapshot) {
        free(c);
        return NULL;
    }
    c->snapshot->refs = 1;
    c->snapshot->exec_reader = PACHA_NO_FD;
    c->snapshot->memory = credential_memory(count, &c->ids);
    if (c->snapshot->memory < 0) {
        free(c->snapshot);
        free(c);

        return NULL;
    }

    c->refs = 1;
    c->registration = 0;

    return c;
}

struct credentials *fork_credentials(const struct credentials *parent)
{
    struct credentials *c = malloc(sizeof *c);
    if (!c) return NULL;
    *c = (struct credentials){.refs = 1, .snapshot = parent->snapshot, .ids = parent->ids};
    ++c->snapshot->refs;
    return c;
}

struct credentials *initial_credentials(const struct lprs_start *start)
{
    const struct file_credentials *inherited = start->inherited_identity
        ? (const struct file_credentials *)LPRS_IDENTITY : NULL;
    struct credentials *c = allocate_credentials(inherited ? inherited->count : 0);
    if (!c) {
        return NULL;
    }

    if (inherited) {
        memcpy(c->ids, inherited, credential_bytes(inherited->count));
        return c;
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

    /* 同一の通常登録を使う最後の参照を外してから失効させる。 */
    if (c->registration) {
        int error = file_revoke(LPRS_FILES, c->registration);
        if (error && error != -ENOENT) {
            _Exit(126);
        }
    }

    struct credential_snapshot *snapshot = c->snapshot;
    if (!--snapshot->refs) {
        if (snapshot->exec_reader >= 0) pacha_sys_fd_close(snapshot->exec_reader);
        credential_unmap(c->ids, c->ids->count);
        pacha_sys_fd_close(snapshot->memory);
        if (snapshot->userns && !--snapshot->userns->refs) free(snapshot->userns);
        free(snapshot);
    }
    free(c);
}

int file_connection(struct credentials *c)
{
    return file_issue(LPRS_FILES, c->snapshot->memory, c->ids->count, FILE_DERIVE, &c->registration);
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

static bool supplementary_group(const struct file_credentials *ids, unsigned gid)
{
    for (unsigned i = 0; i < ids->count; ++i) {
        if (ids->groups[i] == gid) {
            return true;
        }
    }
    return false;
}

bool in_group(const struct file_credentials *ids, unsigned gid)
{
    return ids->group.fs == gid || supplementary_group(ids, gid);
}

bool can_access(const struct file_credentials *ids, unsigned uid, unsigned gid, int mode,
                unsigned mask, bool real)
{
    unsigned user = real ? ids->user.real : ids->user.fs;
    unsigned group = real ? ids->group.real : ids->group.fs;
    unsigned allowed = mode;

    /* 所有者に一致したらグループやその他の許可は参照しない。 */
    if (user == uid) {
        allowed >>= 6;
    } else if (group == gid || supplementary_group(ids, gid)) {
        allowed >>= 3;
    }
    if ((allowed & mask) == mask) {
        return true;
    }
    if ((mask & X_OK) && !(mode & 0111)) {
        return false;
    }

    /* 補助グループの照合は完了したので、検査用に固定長部分だけを使う。 */
    struct file_credentials check;
    if (real) {
        check = *ids;
        check.count = 0;
        check.caps.effective = access_capabilities(ids);
        ids = &check;
    }
    if (mask == R_OK && may_use_capability(ids, LC_DAC_READ_SEARCH)) {
        return true;
    }
    return may_use_capability(ids, LC_DAC_OVERRIDE);
}

bool can_open(const struct file_credentials *ids, unsigned uid, unsigned gid, int mode,
              int flags)
{
    unsigned mask = R_OK | W_OK;
    if ((flags & O_ACCMODE) == O_RDONLY) {
        mask = R_OK;
    } else if ((flags & O_ACCMODE) == O_WRONLY) {
        mask = W_OK;
    }
    return can_access(ids, uid, gid, mode, mask, false);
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
    struct lprs_identity reply = {.result = result, .count = c ? c->ids->count : 0};
    if (c && c->snapshot->userns) {
        reply.private_users = 1;
        reply.local_caps = c->snapshot->local_caps;
    }
    struct pacha_message msg;
    ipc_message(&msg, &reply, sizeof reply);
    if (c) {
        ipc_attach(&msg, c->snapshot->memory, PACHA_R_READ);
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

void inherit_userns(struct credentials *next, const struct credentials *old,
                    struct linux_caps local_caps)
{
    struct user_namespace *ns = old->snapshot->userns;
    if (!ns) return;
    ++ns->refs;
    next->snapshot->userns = ns;
    next->snapshot->local_caps = local_caps;
}

/* 作成者は親で既に root かつ管理権限を持つ単一スレッドに限る。
 * 追加の ID、補助グループ、入れ子の名前空間は未対応。 */
static int new_userns(const struct credentials *old, bool threaded, struct credentials **out)
{
    const struct file_credentials *ids = old->ids;
    const struct file_ids root = {0};
    if (threaded) return -EINVAL;
    if (old->snapshot->userns || ids->count || memcmp(&ids->user, &root, sizeof root) ||
        memcmp(&ids->group, &root, sizeof root) || !may_use_capability(ids, LC_SYS_ADMIN) ||
        !may_use_capability(ids, LC_SETUID) || !may_use_capability(ids, LC_SETGID))
        return -EPERM;

    struct credentials *next = allocate_credentials(0);
    if (!next) return -ENOMEM;
    struct user_namespace *ns = calloc(1, sizeof *ns);
    if (!ns) {
        release_credentials(next);
        return -ENOMEM;
    }
    ns->refs = 1;
    next->snapshot->userns = ns;
    next->snapshot->local_caps = (struct linux_caps){
        .bounding = LC_VALID, .effective = LC_VALID, .permitted = LC_VALID,
        .no_new_privs = ids->caps.no_new_privs,
    };
    *next->ids = *ids;
    next->ids->caps = (struct linux_caps){.no_new_privs = ids->caps.no_new_privs};
    *out = next;
    return 0;
}

/* Supervisor のイベントループで書込み権限と一回限りの設定を同時に検査。
 * 対応する写像は 0 0 1 のみ。範囲を IPC で指定することはできない。 */
int user_map(const struct credentials *caller, const struct credentials *target, int op)
{
    struct user_namespace *ns = target->snapshot->userns;
    if (!op) return ns ? USER_MAP_PRIVATE | ns->maps : 0;
    if (!ns || (op != USER_MAP_UID && op != USER_MAP_GID && op != USER_MAP_DENY_GROUPS))
        return -EPERM;
    if (ns->maps & op) return -EPERM;
    if (op == USER_MAP_DENY_GROUPS && (ns->maps & USER_MAP_GID)) return -EPERM;
    unsigned cap = op == USER_MAP_UID ? LC_SETUID : LC_SETGID;
    if (caller->snapshot->userns) {
        if (caller->snapshot->userns != ns ||
            !(caller->snapshot->local_caps.effective & LC_BIT(cap))) return -EPERM;
    } else if (!may_use_capability(caller->ids, cap)) return -EPERM;
    ns->maps |= op;
    return 0;
}

/* 照会、変更なし、拒否の場合は新しい記録を発行しない。
 * setgroups は件数が同じでも配列の中身が変わり得る。 */
static int prepare_credentials(const struct credentials *caller,
                               const struct lprs_change *request, int input_fd,
                               bool threaded, struct credentials **out)
{
    const struct file_credentials *old = caller->ids;
    const struct user_namespace *ns = caller->snapshot->userns;
    if (request->op == LPRS_CREDENTIALS && request->syscall == SYS_unshare) {
        if (request->args[0] != CLONE_NEWUSER) return -EPERM;
        return new_userns(caller, threaded, out);
    }

    struct file_credentials header = *old;
    if (ns && request->op == LPRS_CREDENTIALS && request->syscall == SYS_execve &&
        (ns->maps & (USER_MAP_UID | USER_MAP_GID)) != (USER_MAP_UID | USER_MAP_GID))
        return -EPERM;
    bool local = ns && request->op == LPRS_CREDENTIALS &&
                 (request->syscall == SYS_capset || request->syscall == SYS_prctl ||
                  request->syscall == SYS_execve);
    if (local) header.caps = caller->snapshot->local_caps;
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
    struct linux_caps caps = caller->snapshot->local_caps;
    if (local) {
        caps = header.caps;
        header.caps = (struct linux_caps){.no_new_privs = caps.no_new_privs};
    }
    if (!replace_groups && !memcmp(old, &header, sizeof header) &&
        !memcmp(&caps, &caller->snapshot->local_caps, sizeof caps)) {
        return 0;
    }

    struct credentials *next = allocate_credentials(header.count);
    if (!next) {
        return -ENOMEM;
    }

    inherit_userns(next, caller, caps);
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
    int result = prepare_credentials(*slot, &request, input_fd, threaded, &next);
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
