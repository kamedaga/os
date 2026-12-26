#define _GNU_SOURCE
#include "virtual.h"
#include "../runtime/lpr_process/capability.h"
#include "../../../filed/include/filed/credential_memory.h"
#include "../../../lpr_supervisor/include/lpr_supervisor/capabilities.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* 参照数と FileD 接続の選択は runtime_lock の下で行う。clone した直後の
 * 兄弟は同じ接続を使う。片方が変更しても他方の端点は閉じない。 */
struct local_credentials {
    struct local_credentials *next;
    const struct file_credentials *ids;
    unsigned refs;
    bool private_users, mapped;
    int port;
    uint64_t owner;
};

static struct local_credentials *snapshots;
static _Thread_local struct local_credentials *current;
static uint64_t last_owner = 1;
static unsigned creation_mask = 0022;

const struct file_credentials *current_credentials(void)
{
    return current->ids;
}

int current_user_maps(void)
{
    if (!current->private_users) return 0;
    /* 両方の写像が確定すれば以降の照会に IPC は不要。 */
    const int ready = USER_MAP_PRIVATE | USER_MAP_UID | USER_MAP_GID;
    if (current->mapped) return ready;
    int maps = job_call(LPRS_USER_MAP, process_id(), 0);
    if (maps >= 0 && (maps & ready) == ready) current->mapped = true;
    return maps;
}

struct local_credentials *credentials_share(void)
{
    ++current->refs;

    return current;
}

void credentials_release(struct local_credentials *c)
{
    if (!c) {
        return;
    }

    --c->refs;
    if (c->refs != 0) {
        return;
    }

    struct local_credentials **link = &snapshots;
    while (*link != c) {
        link = &(*link)->next;
    }
    *link = c->next;

    credential_unmap(c->ids, c->ids->count);
    if (c->port >= 0) {
        pacha_sys_fd_close(c->port);
    }

    free(c);
}

void credentials_enter(struct local_credentials *c)
{
    credentials_release(current);
    current = c;
}

uint64_t credentials_owner(void)
{
    return current->owner;
}

/* fork の準備から clone まで runtime_lock を保持する。親の通し番号は
 * 消費せず、子だけがこの番号で新しい登録を選択する。 */
uint64_t credentials_child_owner(void)
{
    return last_owner + 1;
}

void credentials_fork_port(int port)
{
    if (port < 0) return;
    pacha_sys_fd_close(current->port);
    current->port = port;
    current->owner = credentials_child_owner();
    last_owner = current->owner;
    credentials_select();
}

void credentials_after_fork(void)
{
    /* 他の Thread 専用の資格情報と FileD 端点は子に残さない。 */
    struct local_credentials *entry = snapshots;
    while (entry) {
        struct local_credentials *next = entry->next;
        entry->refs = 1;
        if (entry != current) {
            credentials_release(entry);
        }
        entry = next;
    }
    credentials_select();
}

void credentials_select(void)
{
    if (current) {
        __pacha_files_select(current->port, current->owner, creation_mask);
    }
}

static const struct file_credentials *snapshot(const struct ipc_inbox *box, unsigned count)
{
    const struct pacha_message *m = &box->delivery.message;
    if (!m->count || m->rights[0] != PACHA_R_READ) {
        return NULL;
    }

    const struct file_credentials *ids = credential_view(m->fd[0], count);
    if (ids && ids->count != count) {
        credential_unmap(ids, count);

        return NULL;
    }

    return ids;
}

int read_credentials(int pid, int tid, const struct file_credentials **out, struct lprs_identity *info)
{
    if (reserve_handles(2)) {
        return -EMFILE;
    }

    struct lprs_request req = {LPRS_PROC_IDS, pid, tid};

    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_identity reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 1, PACHA_FOREVER};

    int error = ipc_call(job_port(), &msg, limit, &box);
    if (!error && box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }

    if (!reply.result) {
        if (info) *info = reply;
        *out = snapshot(&box, reply.count);
        if (!*out) {
            reply.result = -ENOMEM;
        }
    }

    ipc_release(&box);

    return reply.result;
}

void credentials_init(void)
{
    current = calloc(1, sizeof *current);
    if (!current) {
        _Exit(126);
    }

    struct lprs_identity info = {0};
    int error = read_credentials(process_id(), thread_id(), &current->ids, &info);
    current->private_users = info.private_users;
    if (error) {
        _Exit(126);
    }

    snapshots = current;
    current->refs = 1;
    const struct lprs_start *start = launch_info();
    bool packed_only = start->program_size && !start->exec_pid;
    current->port = packed_only ? -1 : LPRS_FILES;

    if (start->exec_pid) {
        creation_mask = start->exec_mask;
    }

    current->owner = ++last_owner;

    credentials_select();
}

/* Supervisor は返信と同時に変更を確定する。新しい記録を読めない場合に
 * 旧権限でゲストを再開しないよう、ここで実行を打ち切る。 */
static void install_credentials(struct local_credentials *next, struct ipc_inbox *box,
                                unsigned group_count)
{
    bool has_files = !launch_info()->program_size || launch_info()->exec_pid;
    if (box->delivery.message.count != (has_files ? 2 : 1)) {
        _Exit(126);
    }

    next->ids = snapshot(box, group_count);
    if (!next->ids) {
        _Exit(126);
    }

    next->next = snapshots;
    snapshots = next;
    next->refs = 1;
    next->port = has_files ? ipc_detach(box, 1) : -1;
    next->owner = ++last_owner;

    __pacha_files_select(next->port, next->owner, creation_mask);
    credentials_enter(next);
}

static long change(const struct lprs_change *req, int input_fd)
{
    int prepared = __pacha_files_prepare_change();
    if (prepared) return prepared;
    if (reserve_handles(3)) {
        return -EMFILE;
    }

    struct local_credentials *next = calloc(1, sizeof *next);
    if (!next) {
        return -ENOMEM;
    }

    struct pacha_message msg;
    ipc_message(&msg, req, sizeof *req);
    if (input_fd >= 0) {
        ipc_attach(&msg, input_fd, PACHA_R_READ);
    }

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_identity reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 2, PACHA_FOREVER};

    int error = ipc_call(job_port(), &msg, limit, &box);
    if (!error && box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }

    if (!reply.result && box.delivery.message.count) {
        next->private_users = reply.private_users;
        install_credentials(next, &box, reply.count);
    } else {
        free(next);
    }

    ipc_release(&box);

    return reply.result;
}

long write_attribute(int attr, const void *data, size_t length)
{
    if (attr == ATTR_PREVIOUS) {
        return -EACCES;
    }
    const char *text = data;
    size_t size = length;
    if (size && (text[size - 1] == '\n' || text[size - 1] == 0)) {
        --size;
    }
    if (size >= FILE_CONTEXT_BYTES || memchr(text, 0, size)) {
        return -EINVAL;
    }

    struct file_credentials *view;
    int memory = credential_memory(0, &view);
    if (memory < 0) {
        return memory;
    }
    memcpy(view, text, size);
    ((char *)view)[size] = 0;
    credential_unmap(view, 0);

    struct lprs_change request = {.op = LPRS_SET_ATTRIBUTE, .attribute = attr};
    long result = change(&request, memory);
    pacha_sys_fd_close(memory);
    return result ? result : (long)length;
}

int credentials_exec(void)
{
    return change(&(struct lprs_change){.op = LPRS_CREDENTIALS, .syscall = SYS_execve}, -1);
}

static long set_groups(unsigned count, const uint32_t *list)
{
    if (!capable(current->ids, LC_SETGID)) {
        return -EPERM;
    }

    if (count > FILE_GROUPS_MAX) {
        return -EINVAL;
    }

    if (!guest_accessible(list, count * sizeof *list, PACHA_VM_READ)) {
        return -EFAULT;
    }

    int fd = -1;
    if (count) {
        if (reserve_handles(1)) {
            return -EMFILE;
        }

        struct file_credentials *copy;
        fd = credential_memory(count, &copy);
        if (fd < 0) {
            return fd;
        }

        memcpy(copy->groups, list, count * sizeof *list);
        credential_unmap(copy, count);
    }

    struct lprs_change req = {.op = LPRS_CREDENTIALS, .syscall = SYS_setgroups, .args = {count}};
    long rc = change(&req, fd);
    if (fd >= 0) {
        pacha_sys_fd_close(fd);
    }

    return rc;
}

/* Linux の capset は各集合を下位ワードから順に渡す。 */
static long cap_set(int tid, const lpr_linux_capability_data_t *data, unsigned words)
{
    if (tid && tid != thread_id()) {
        return -EPERM;
    }

    if (!guest_accessible(data, words * sizeof *data, PACHA_VM_READ)) {
        return -EFAULT;
    }

    struct lprs_change req = {.op = LPRS_CREDENTIALS, .syscall = SYS_capset};
    for (unsigned i = 0; i < words; ++i) {
        req.args[0] |= (uint64_t)data[i].effective << (32 * i);
        req.args[1] |= (uint64_t)data[i].permitted << (32 * i);
        req.args[2] |= (uint64_t)data[i].inheritable << (32 * i);
    }

    for (int i = 0; i < 3; ++i) {
        req.args[i] &= LC_VALID;
    }

    return change(&req, -1);
}

static long cap_get(int tid, lpr_linux_capability_data_t *data, unsigned words)
{
    if (tid < 0) {
        return -EINVAL;
    }

    if (!guest_accessible(data, words * sizeof *data, PACHA_VM_WRITE)) {
        return -EFAULT;
    }

    /* 自分の照会にも process:getcap が必要。 */
    struct lprs_request request = {.op = LPRS_GET_CAPS, .target = tid ? tid : thread_id()};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);

    struct lprs_cap_result c = {.result = -EIO};
    struct pacha_receive limit = {sizeof c, 0, PACHA_FOREVER};
    struct ipc_inbox box = IPC_INBOX_INIT;
    int error = ipc_call(job_port(), &msg, limit, &box);
    if (!error && box.delivery.message.size == sizeof c) {
        memcpy(&c, box.delivery.message.data, sizeof c);
    }
    ipc_release(&box);
    if (c.result) {
        return c.result;
    }

    for (unsigned i = 0; i < words; ++i) {
        data[i].effective = c.effective >> (32 * i);
        data[i].permitted = c.permitted >> (32 * i);
        data[i].inheritable = c.inheritable >> (32 * i);
    }

    return 0;
}

static long cap_call(lpr_linux_capability_header_t *head, lpr_linux_capability_data_t *data,
                     bool set)
{
    if (!guest_accessible(head, sizeof *head, PACHA_VM_READ)) {
        return -EFAULT;
    }

    unsigned words;

    switch (head->version) {
    case LPR_LINUX_CAPABILITY_VERSION_1:
        words = 1;
        break;

    case LPR_LINUX_CAPABILITY_VERSION_2:
    case LPR_LINUX_CAPABILITY_VERSION_3:
        words = 2;
        break;

    default:
        if (!guest_accessible(head, sizeof head->version, PACHA_VM_WRITE)) {
            return -EFAULT;
        }

        head->version = LPR_LINUX_CAPABILITY_VERSION_3;

        return !set && !data ? 0 : -EINVAL;
    }

    if (!set && !data) {
        return 0;
    }

    if (set) {
        return cap_set(head->pid, data, words);
    }

    return cap_get(head->pid, data, words);
}

static long get_ids(struct file_ids ids, unsigned *real, unsigned *effective, unsigned *saved)
{
    if (!guest_accessible(real, sizeof *real, PACHA_VM_WRITE) ||
        !guest_accessible(effective, sizeof *effective, PACHA_VM_WRITE) ||
        !guest_accessible(saved, sizeof *saved, PACHA_VM_WRITE)) {
        return -EFAULT;
    }

    *real = ids.real;
    *effective = ids.effective;
    *saved = ids.saved;

    return 0;
}

static long get_groups(const struct file_credentials *ids, int capacity, uint32_t *groups)
{
    if (!capacity) {
        return ids->count;
    }

    if (capacity < (int)ids->count) {
        return -EINVAL;
    }

    size_t bytes = ids->count * sizeof *groups;
    if (!guest_accessible(groups, bytes, PACHA_VM_WRITE)) {
        return -EFAULT;
    }

    if (bytes) {
        memcpy(groups, ids->groups, bytes);
    }

    return ids->count;
}

long credential_call(registers *r)
{
    const struct file_credentials *ids = current->ids;
    unsigned n = r->rax;

    struct lprs_change req = {
        .op = LPRS_CREDENTIALS,
        .syscall = n,
        .args = {r->rdi, r->rsi, r->rdx, r->r10, r->r8},
    };

    /* root だけを写像できる。未設定中は親側の ID を公開しない。 */
    if (current->private_users &&
        (n == SYS_getuid || n == SYS_geteuid || n == SYS_getgid || n == SYS_getegid ||
         n == SYS_getresuid || n == SYS_getresgid)) {
        int maps = current_user_maps();
        if (maps < 0) return maps;
        bool group = n == SYS_getgid || n == SYS_getegid || n == SYS_getresgid;
        unsigned id = mapped_id(maps, group ? USER_MAP_GID : USER_MAP_UID, 0);
        if (n == SYS_getresuid || n == SYS_getresgid)
            return get_ids((struct file_ids){id, id, id, id}, (void *)r->rdi, (void *)r->rsi,
                           (void *)r->rdx);
        return id;
    }
    switch (n) {
    case SYS_capget:
    case SYS_capset:
        return cap_call((void *)r->rdi, (void *)r->rsi, n == SYS_capset);

    case SYS_getuid:
        return ids->user.real;

    case SYS_geteuid:
        return ids->user.effective;

    case SYS_getgid:
        return ids->group.real;

    case SYS_getegid:
        return ids->group.effective;

    case SYS_getresuid:
        return get_ids(ids->user, (void *)r->rdi, (void *)r->rsi, (void *)r->rdx);

    case SYS_getresgid:
        return get_ids(ids->group, (void *)r->rdi, (void *)r->rsi, (void *)r->rdx);

    case SYS_getgroups:
        return get_groups(ids, r->rdi, (void *)r->rsi);

    case SYS_setgroups:
        return set_groups(r->rdi, (void *)r->rsi);

    case SYS_umask: {
        long previous = change(&req, -1);
        if (previous >= 0) {
            creation_mask = r->rdi & 0777;
            credentials_select();
        }

        return previous;
    }

    case SYS_setfsuid:
    case SYS_setfsgid: {
        unsigned previous = n == SYS_setfsuid ? ids->user.fs : ids->group.fs;
        change(&req, -1);

        return previous;
    }

    default:
        return change(&req, -1);
    }
}
