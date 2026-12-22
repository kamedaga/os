#define _GNU_SOURCE
#include "descriptors.h"
#include <pacha/channel.h>
#include <string.h>

/* 読取りはプロセス共通のスナップショットを使う。変更の可否と新しい
 * FileD 接続の発行は、呼出元を識別できる Supervisor がまとめて扱う。 */
struct file_credentials identity;

void credentials_init(void)
{
    unsigned u = launch_info()->uid, g = launch_info()->gid;
    identity = (struct file_credentials){.user = {u,u,u,u}, .group = {g,g,g,g}, .mask = 0022};
}

static long change(struct lprs_change *req)
{
    if (reserve_handles(2)) return -EMFILE;
    struct pacha_message msg;
    ipc_message(&msg, req, sizeof *req);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_identity reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 1, PACHA_FOREVER};
    if (!ipc_call(job_port(), &msg, limit, &box) && box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    if (!reply.result) {
        if (box.delivery.message.count) __pacha_files_rebind(ipc_detach(&box, 0), reply.credentials.mask);
        identity = reply.credentials;
    }
    ipc_release(&box);
    return reply.result;
}

long credential_call(registers *r)
{
    unsigned n = r->rax;
    unsigned *a = (void *)r->rdi, *b = (void *)r->rsi, *c = (void *)r->rdx;
    int count = r->rdi;
    struct lprs_change req = {LPRS_CREDENTIALS, n, {r->rdi, r->rsi, r->rdx}};
    unsigned previous = 0;
    switch (n) {
    case SYS_getuid: return identity.user.real;
    case SYS_geteuid: return identity.user.effective;
    case SYS_getgid: return identity.group.real;
    case SYS_getegid: return identity.group.effective;
    case SYS_getresuid: case SYS_getresgid: {
        if (!a || !b || !c) return -EFAULT;
        struct file_ids id = n == SYS_getresuid ? identity.user : identity.group;
        *a = id.real;
        *b = id.effective;
        *c = id.saved;
        return 0;
    }
    case SYS_getgroups:
        if (!count) return identity.count;
        if (count < (int)identity.count) return -EINVAL;
        if (!b && identity.count) return -EFAULT;
        if (identity.count) memcpy(b, identity.groups, identity.count * sizeof *b);
        return identity.count;
    case SYS_setgroups:
        if ((unsigned)count > FILE_GROUPS) return -EINVAL;
        if (count && !b) return -EFAULT;
        if (count) memcpy(req.args + 1, b, count * sizeof *b);
        break;
    case SYS_umask: previous = identity.mask; break;
    case SYS_setfsuid: previous = identity.user.fs; break;
    case SYS_setfsgid: previous = identity.group.fs; break;
    }
    long rc = change(&req);
    return rc ? rc : (long)previous;
}
