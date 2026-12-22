/* SPDX-License-Identifier: MIT */
#include "dispatch/files.h"
#include <pacha/capsule.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include "../../../kobox2/linux-sandbox/kobox/boot/fs_layout.h"

enum role { MANAGER, CLIENT, FILE_HANDLE };

struct channel {
    struct channel *next, **previous;
    int fd;
    enum role role;
    unsigned grants;
    struct filed_client *client;
    struct filed_file file;
};

struct dispatcher {
    filed_runtime_t *rt;
    int set;
    bool stopping;
    struct channel *channels;
};

static int subscribe(struct dispatcher *d, struct channel *ch)
{
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD,
        .fd = ch->fd,
        .conditions = PACHA_READABLE | PACHA_PEER_CLOSED,
        .cookie = (uintptr_t)ch,
    };
    int rc = pacha_sys_wait_control(d->set, add);
    if (rc)
        return -ENOMEM;
    ch->previous = &d->channels;
    ch->next = d->channels;
    if (ch->next)
        ch->next->previous = &ch->next;
    d->channels = ch;
    return 0;
}

/* 端点の切断順は保証されない。受付端を失っても最後のファイルを閉じるまで
 * 資格情報を残し、同じバッチに入った他のcookieを無効化しない。 */
static int retire(struct dispatcher *d, struct channel *ch)
{
    struct filed_client *client = ch->client;
    if (ch->role == FILE_HANDLE) {
        d->rt->actor = client;
        int rc = d->rt->storage_generation ? filed_file_close(d->rt, &ch->file) : -EIO;
        d->rt->actor = NULL;
        if (rc)
            fprintf(stderr, "filed: close failed (%d)\n", rc);
        file_unmap_window(ch->file.window, ch->file.window_size);
        if (client)
            --client->open_files;
    } else if (ch->role == CLIENT) {
        client->fd = PACHA_NO_FD;
    }
    int rc = pacha_sys_fd_close(ch->fd);
    *ch->previous = ch->next;
    if (ch->next)
        ch->next->previous = ch->previous;
    free(ch);
    if (rc)
        return -EIO;
    if (client && client->fd < 0 && !client->open_files)
        return filed_client_release(d->rt, client);
    return 0;
}

static int register_client(struct dispatcher *d, int64_t subject, unsigned extra,
                           const struct file_credentials *ids, bool readonly, struct ipc_inbox *box,
                           const struct channel *issuer, const struct fs_layout *layout)
{
    if (extra & ~(FILE_ALLOW_GETDENTS | FILE_ALLOW_REMOVE | FILE_ALLOW_RENAME | FILE_ALLOW_IDENTITY | FILE_ALLOW_SETATTR))
        return -EINVAL;
    uint8_t wire[KB2_FILESYSTEM_REQUEST_SIZE + KB2_FILESYSTEM_CREDENTIALS_SIZE + sizeof ids->groups + sizeof(struct fs_layout)] = {0};
    kb2_fs_credentials_t credentials = {.umask = 0022};
    size_t size = KB2_FILESYSTEM_REQUEST_SIZE + KB2_FILESYSTEM_CREDENTIALS_SIZE;
    if (layout) {
        credentials.uid = credentials.euid = credentials.suid = credentials.fsuid = layout->uid;
        credentials.gid = credentials.egid = credentials.sgid = credentials.fsgid = layout->gid;
    }
    if (ids) {
        if (ids->count > FILE_GROUPS || ids->mask > 0777) return -EINVAL;
        credentials = (kb2_fs_credentials_t){
            .uid = ids->user.real, .euid = ids->user.effective,
            .suid = ids->user.saved, .fsuid = ids->user.fs,
            .gid = ids->group.real, .egid = ids->group.effective,
            .sgid = ids->group.saved, .fsgid = ids->group.fs, .umask = ids->mask,
        };
        memcpy(wire + size, ids->groups, ids->count * sizeof(uint32_t));
    }
    int rc = kb2_fs_credentials_encode(
        wire + KB2_FILESYSTEM_REQUEST_SIZE, KB2_FILESYSTEM_CREDENTIALS_SIZE, &credentials);
    if (rc)
        return rc;
    /* 管理端はrootだけが持つ。通常サービスには実行用の名前空間を公開しない。 */
    kb2_fs_request_t request = {
        .opcode = KB2_FILESYSTEM_OP_CLIENT_REGISTER,
        .offset = subject,
        .credential_generation = 1,
        .capabilities = KB2_FILESYSTEM_RIGHT_LOOKUP | KB2_FILESYSTEM_RIGHT_READ |
                        KB2_FILESYSTEM_RIGHT_WRITE | KB2_FILESYSTEM_RIGHT_CREATE |
                        KB2_FILESYSTEM_RIGHT_STAT,
        .data = {KB2_FILESYSTEM_REQUEST_SIZE, KB2_FILESYSTEM_CREDENTIALS_SIZE},
    };
    if (ids && ids->count) {
        request.groups.offset = size;
        request.groups.length = ids->count * sizeof(uint32_t);
        size += request.groups.length;
    }
    /* 発行元は受信した端点で決まる。依頼側に登録番号は選ばせない。 */
    if (issuer) request.handle = issuer->client->id;
    if (layout) {
        request.length = sizeof *layout;
        memcpy(wire + size, layout, sizeof *layout);
        size += sizeof *layout;
    }
    struct channel *ch = calloc(1, sizeof *ch);
    if (!ch)
        return -ENOMEM;
    int caller;
    if (extra & FILE_ALLOW_GETDENTS) request.capabilities |= KB2_FILESYSTEM_RIGHT_GETDENTS;
    if (extra & FILE_ALLOW_REMOVE) request.capabilities |= KB2_FILESYSTEM_RIGHT_REMOVE;
    if (extra & FILE_ALLOW_RENAME) request.capabilities |= KB2_FILESYSTEM_RIGHT_RENAME;
    if (extra & FILE_ALLOW_SETATTR) request.capabilities |= KB2_FILESYSTEM_RIGHT_SETATTR;
    /* 通常のRPCと直接キューで同じ読み取り権限を使う。 */
    if (readonly)
        request.capabilities &= KB2_FILESYSTEM_RIGHT_LOOKUP | KB2_FILESYSTEM_RIGHT_READ |
                                KB2_FILESYSTEM_RIGHT_STAT | KB2_FILESYSTEM_RIGHT_GETDENTS;
    uint64_t id;
    rc = filed_client_create(d->rt, &request, wire, size, &caller, &id);
    if (rc) {
        free(ch);
        return rc;
    }
    ch->role = CLIENT;
    ch->grants = extra;
    ch->client = filed_client_find(d->rt, id);
    if (!ch->client) {
        pacha_sys_fd_close(caller);
        free(ch);
        return -EIO;
    }
    ch->client->creation_mask = credentials.umask;
    ch->fd = ch->client->fd;
    rc = subscribe(d, ch);
    if (rc) {
        filed_client_release(d->rt, ch->client);
        free(ch);
    } else {
        struct pacha_message msg;
        struct file_response response = {.client = id};
        ipc_message(&msg, &response, sizeof response);
        ipc_attach(&msg, caller, PACHA_R_CALL | PACHA_R_TRANSFER);
        rc = ipc_reply(box, &msg);
        if (rc)
            retire(d, ch);
    }
    pacha_sys_fd_close(caller);
    return rc;
}

static int connect_file(struct dispatcher *d,
                        struct filed_client *client,
                        struct ipc_inbox *box,
                        const struct filed_file *source, size_t requested)
{
    if (requested && (client || source)) return -EPERM;
    if (requested && requested != FILE_IMAGE_WINDOW)
        return -EINVAL;
    size_t bytes = requested ? requested : FILE_WINDOW;
    struct channel *ch = calloc(1, sizeof *ch);
    if (!ch)
        return -ENOMEM;
    struct pacha_pair pair;
    int rc = ipc_pair(1, PACHA_R_CALL | PACHA_R_TRANSFER, PACHA_R_RECV | PACHA_R_WAIT, &pair);
    if (rc) {
        free(ch);
        return -ENFILE;
    }
    ch->role = FILE_HANDLE;
    ch->client = client;
    ch->fd = pair.second;
    uint64_t rw = PACHA_R_READ | PACHA_R_WRITE;
    struct pacha_alloc alloc = {{PACHA_NO_FD, 0, rw | PACHA_R_TRANSFER}, bytes};
    int fd = pacha_sys_memory_create(alloc);
    ch->file.window_size = bytes;
    ch->file.window = fd < 0 ? NULL : file_map_window(fd, bytes);
    /* 呼出端を渡した直後から要求が届くので、監視登録の成功が公開条件。 */
    if (!ch->file.window || subscribe(d, ch)) {
        file_unmap_window(ch->file.window, ch->file.window_size);
        pacha_sys_fd_close(pair.second);
        free(ch);
        rc = -ENOMEM;
    } else {
        if (client)
            ++client->open_files;
        if (source) {
            kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_DUP, .handle = source->handle};
            kb2_fs_response_t copied;
            rc = filed_storage_request(d->rt, &request, NULL, 0, &copied, NULL, 0);
            if (!rc) {
                ch->file.handle = copied.handle;
                ch->file.opened = true;
                ch->file.readable = source->readable;
                ch->file.writable = source->writable;
            }
        }
        struct pacha_message msg;
        struct file_response reply = {.handle = source ? ch->file.handle : 0};
        ipc_message(&msg, &reply, sizeof reply);
        /* 複製済みの端点はopen済みで、接続や資格情報の操作には使えない。 */
        uint64_t transfer = source ? PACHA_R_TRANSFER : 0;
        ipc_attach(&msg, pair.first, PACHA_R_CALL | transfer);
        ipc_attach(&msg, fd, rw | transfer);
        if (!rc)
            rc = ipc_reply(box, &msg);
        if (rc)
            retire(d, ch);
    }
    if (fd >= 0)
        pacha_sys_fd_close(fd);
    pacha_sys_fd_close(pair.first);
    return rc;
}

static int64_t handle_request(struct dispatcher *d,
                              struct channel *ch,
                              struct ipc_inbox *box,
                              struct file_request q,
                              struct file_info *info)
{
    struct filed_file *file = &ch->file;
    if (q.op == FILE_CLOSE)
        return filed_file_close(d->rt, file);
    if (file->lane)
        return -EBUSY;
    switch (q.op) {
    case FILE_DUP:
        if (!ch->client || !file->opened || file->executable)
            return -EBADF;
        if (file_reserve_fds(PACHA_IPC_FDS + 4))
            return -ENFILE;
        return connect_file(d, ch->client, box, file, 0);
    case FILE_ATTACH:
        return filed_attach(d->rt, file, box);
    case FILE_SHARED:
        return filed_shared(d->rt, file, q, box);
    case FILE_SNAPSHOT:
        return filed_snapshot(d->rt, file, q, box);
    default:
        return filed_file_request(d->rt, file, q, info);
    }
}

static int dispatch(struct dispatcher *d, struct channel *ch)
{
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, 0};
    int rc = ipc_receive(ch->fd, limit, &box);
    if (rc == PACHA_AGAIN || rc == PACHA_TIMEOUT)
        return 0;
    if (rc == PACHA_CLOSED) {
        if (ch->role != MANAGER)
            return retire(d, ch);
        d->stopping = true;
        return 0;
    }
    if (rc)
        return rc;
    struct file_request q = {0};
    struct file_response answer = {.result = -EINVAL};
    bool closing = false;
    /* 名前空間の発行端だけがさらに子を作れる。一般の利用端からは
     * 新しい資格情報も名前空間も発行しない。 */
    if (box.delivery.message.count == 1 && box.delivery.message.size == sizeof q &&
        box.delivery.reply >= 0) {
        memcpy(&q, box.delivery.message.data, sizeof q);
        answer.result = -EPERM;
        if (q.op == FILE_NAMESPACE && ch->role == CLIENT && (ch->grants & FILE_ALLOW_IDENTITY) &&
            box.delivery.message.rights[0] == (PACHA_R_READ | PACHA_R_TRANSFER)) {
            if (file_reserve_fds(3)) {
                answer.result = -ENFILE;
                goto reply;
            }
            struct pacha_mapping map = {
                .source = box.delivery.message.fd[0], .address = 0x60000000, .bytes = 4096,
                .protection = PACHA_VM_READ, .ceiling = PACHA_VM_READ, .placement = PACHA_HINT,
            };
            struct pacha_value addr;
            if (!pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1}, &addr, 1)) {
                answer.result = register_client(d, ch->client->pid, ch->grants, NULL, false,
                                                &box, ch, (const void *)addr.value);
                file_unmap_window((void *)addr.value, 4096);
            }
        }
    } else if (!box.delivery.message.count && box.delivery.message.size == sizeof(struct file_identity) &&
        box.delivery.reply >= 0) {
        struct file_identity request;
        memcpy(&request, box.delivery.message.data, sizeof request);
        if (ch->role != CLIENT || !(ch->grants & FILE_ALLOW_IDENTITY))
            answer.result = -EPERM;
        else if (file_reserve_fds(3))
            answer.result = -ENFILE;
        else if (request.op == FILE_DERIVE || request.op == FILE_DERIVE_READONLY)
            answer.result = register_client(d, ch->client->pid, ch->grants & ~FILE_ALLOW_IDENTITY,
                                            &request.credentials, request.op == FILE_DERIVE_READONLY, &box, ch, NULL);
    } else if (!box.delivery.message.count && box.delivery.message.size == sizeof q &&
        box.delivery.reply >= 0) {
        memcpy(&q, box.delivery.message.data, sizeof q);
        if (ch->role == FILE_HANDLE) {
            d->rt->actor = ch->client;
            closing = q.op == FILE_CLOSE;
            answer.result = handle_request(d, ch, &box, q, &answer.info);
            if (q.op == FILE_OPEN && !answer.result)
                answer.handle = ch->file.handle;
            d->rt->actor = NULL;
        } else if (file_reserve_fds(PACHA_IPC_FDS + 4)) {
            answer.result = -ENFILE;
        } else if (q.op == FILE_CONNECT) {
            answer.result = connect_file(d, ch->client, &box, NULL, q.length);
        } else if (q.op == FILE_REGISTER) {
            answer.result = ch->role == MANAGER ? register_client(d, q.offset, q.flags, NULL, false, &box, NULL, NULL) : -EPERM;
        }
    }
reply:
    if (box.delivery.reply >= 0) {
        struct pacha_message reply;
        ipc_message(&reply, &answer, sizeof answer);
        ipc_reply(&box, &reply);
    }
    ipc_release(&box);
    /* 返信権が属する端点は、返信を確定してから閉じる。 */
    return closing ? retire(d, ch) : 0;
}

int filed_runtime_serve(filed_runtime_t *rt)
{
    if (file_reserve_fds(PACHA_IPC_FDS + 2))
        return -ENFILE;
    struct dispatcher d = {.rt = rt};
    d.set =
        pacha_sys_wait_bind((struct pacha_create){PACHA_NO_FD, 0, PACHA_R_CONTROL | PACHA_R_WAIT});
    if (d.set < 0)
        return d.set;
    struct channel *manager = calloc(1, sizeof *manager);
    int rc = -ENOMEM;
    if (manager) {
        manager->fd = rt->client_endpoint_fd;
        manager->role = MANAGER;
        rc = subscribe(&d, manager);
        if (rc)
            free(manager);
    }
    if (!rc)
        rc = capsule_ready();
    while (!rc && !d.stopping) {
        struct pacha_event events[PACHA_BATCH];
        int n =
            pacha_sys_wait_next(d.set, (struct pacha_value){PACHA_FOREVER}, events, PACHA_BATCH);
        if (n < 0) {
            rc = n;
            break;
        }
        for (int i = 0; i < n && !rc && !d.stopping; ++i) {
            rc = dispatch(&d, (struct channel *)(uintptr_t)events[i].cookie);
            /* 管理要求の成否が曖昧になった世代では残りの要求も処理できない。 */
            if (!rt->storage_generation)
                rc = -EIO;
        }
    }
    while (d.channels) {
        int error = retire(&d, d.channels);
        if (!rc)
            rc = error;
    }
    pacha_sys_fd_close(d.set);
    return rc;
}
