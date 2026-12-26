/* SPDX-License-Identifier: MIT */
#include "../include/filed/credential_memory.h"
#include "dispatch/rx.h"
#include <pacha/capsule.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/random.h>
#include "filed/storage.h"
#include "../../../kobox2/linux-sandbox/kobox/boot/fs_layout.h"
#include "../../../kobox2/linux-sandbox/kobox/boot/fs_exec_attributes.h"

enum role { MANAGER, CLIENT, FILE_HANDLE };

struct channel {
    struct channel *next, **previous;
    int fd;
    enum role role;
    unsigned grants;
    struct filed_client *client;
    struct filed_file file;
    struct file_ticket ticket;
    bool delegated;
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
    if (rc) {
        return -ENOMEM;
    }
    ch->previous = &d->channels;
    ch->next = d->channels;
    if (ch->next) {
        ch->next->previous = &ch->next;
    }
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
        if (rc) {
            fprintf(stderr, "filed: close failed (%d)\n", rc);
        }
        file_unmap_window(ch->file.window, ch->file.window_size);
        if (client) {
            --client->open_files;
        }
    } else if (ch->role == CLIENT) {
        client->fd = PACHA_NO_FD;
    }
    int rc = pacha_sys_fd_close(ch->fd);
    *ch->previous = ch->next;
    if (ch->next) {
        ch->next->previous = ch->previous;
    }
    free(ch);
    if (rc) {
        return -EIO;
    }
    if (client && client->fd < 0 && !client->open_files) {
        return filed_client_release(d->rt, client);
    }
    return 0;
}

/* 登録用 RPC の二つの文字列欄は、発行端が与えた主体と作成時の指定。
 * 通常の VFS 要求は登録済みの資格情報だけを参照する。 */
static void append_context(uint8_t *wire, size_t *used, kb2_fs_span_t *span,
                           const char *text)
{
    if (!*text) {
        return;
    }
    span->offset = *used;
    span->length = strlen(text) + 1;
    memcpy(wire + *used, text, span->length);
    *used += span->length;
}

static int register_client(struct dispatcher *d, int64_t subject, unsigned extra,
                           const struct file_credentials *ids, unsigned operation,
                           struct ipc_inbox *box, const struct channel *issuer,
                           const struct fs_layout *layout)
{
    if ((extra & FILE_ALLOW_POLICY) && (extra != FILE_ALLOW_POLICY || issuer)) {
        return -EPERM;
    }
    if (extra & ~(FILE_ALLOW_GETDENTS | FILE_ALLOW_REMOVE | FILE_ALLOW_RENAME |
                  FILE_ALLOW_IDENTITY | FILE_ALLOW_SETATTR | FILE_ALLOW_SELINUX |
                  FILE_ALLOW_POLICY)) {
        return -EINVAL;
    }
    if (ids && (ids->count > FILE_GROUPS_MAX || ids->mask > 0777)) {
        return -EINVAL;
    }
    size_t tail = ids ? ids->count * sizeof(uint32_t) : layout ? sizeof *layout : 0;
    if (ids) {
        if (!memchr(ids->security.context, 0, FILE_CONTEXT_BYTES) ||
            !memchr(ids->security.fscreate, 0, FILE_CONTEXT_BYTES)) {
            return -EINVAL;
        }
        tail += sizeof ids->security;
    }

    uint8_t *wire =
        calloc(1, KB2_FILESYSTEM_REQUEST_SIZE + KB2_FILESYSTEM_CREDENTIALS_SIZE + tail);
    if (!wire) {
        return -ENOMEM;
    }
    kb2_fs_credentials_t credentials = {.umask = 0022};
    size_t size = KB2_FILESYSTEM_REQUEST_SIZE + KB2_FILESYSTEM_CREDENTIALS_SIZE;
    if (layout) {
        credentials.uid = credentials.euid = credentials.suid = credentials.fsuid = layout->uid;
        credentials.gid = credentials.egid = credentials.sgid = credentials.fsgid = layout->gid;
    }
    if (ids) {
        credentials = (kb2_fs_credentials_t){
            .uid = ids->user.real,
            .euid = ids->user.effective,
            .suid = ids->user.saved,
            .fsuid = ids->user.fs,
            .gid = ids->group.real,
            .egid = ids->group.effective,
            .sgid = ids->group.saved,
            .fsgid = ids->group.fs,
            .umask = ids->mask,
            .cap_effective = ids->caps.effective,
            .cap_permitted = ids->caps.permitted,
            .cap_inheritable = ids->caps.inheritable,
            .cap_ambient = ids->caps.ambient,
            .securebits = ids->caps.securebits,
        };
        memcpy(wire + size, ids->groups, ids->count * sizeof(uint32_t));
    }

    int rc = kb2_fs_credentials_encode(wire + KB2_FILESYSTEM_REQUEST_SIZE,
                                       KB2_FILESYSTEM_CREDENTIALS_SIZE, &credentials);
    if (rc) {
        free(wire);
        return rc;
    }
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
    if (ids) {
        const char *context = ids->security.context;
        if (!*context) {
            context = "system_u:system_r:workload_t";
        }
        append_context(wire, &size, &request.path, context);
        append_context(wire, &size, &request.second_path, ids->security.fscreate);
    }

    /* 発行元は受信した端点で決まる。依頼側に登録番号は選ばせない。 */
    if (issuer) {
        request.handle = issuer->client->id;
    }
    if (layout) {
        request.length = sizeof *layout;
        memcpy(wire + size, layout, sizeof *layout);
        size += sizeof *layout;
    }
    struct channel *ch = calloc(1, sizeof *ch);
    if (!ch) {
        free(wire);
        return -ENOMEM;
    }
    int caller;
    if (extra & FILE_ALLOW_SELINUX) {
        request.flags |= FS_REGISTER_SELINUX_ADMIN;
    }
    if (extra & FILE_ALLOW_GETDENTS) {
        request.capabilities |= KB2_FILESYSTEM_RIGHT_GETDENTS;
    }
    if (extra & FILE_ALLOW_REMOVE) {
        request.capabilities |= KB2_FILESYSTEM_RIGHT_REMOVE;
    }
    if (extra & FILE_ALLOW_RENAME) {
        request.capabilities |= KB2_FILESYSTEM_RIGHT_RENAME;
    }
    if (extra & FILE_ALLOW_SETATTR) {
        request.capabilities |= KB2_FILESYSTEM_RIGHT_SETATTR;
    }
    /* 通常のRPCと直接キューで同じ読み取り権限を使う。 */
    if (operation == FILE_DERIVE_READONLY) {
        request.capabilities &= KB2_FILESYSTEM_RIGHT_LOOKUP | KB2_FILESYSTEM_RIGHT_READ |
                                KB2_FILESYSTEM_RIGHT_STAT | KB2_FILESYSTEM_RIGHT_GETDENTS;
    }
    uint64_t id;
    rc = filed_client_create(d->rt, &request, wire, size, &caller, &id);
    free(wire);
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
    if (ids && issuer) {
        ch->client->issuer = issuer->client->id;
    }

    ch->client->policy_reader = extra == FILE_ALLOW_POLICY;
    ch->client->exec_reader = operation == FILE_DERIVE_EXEC;
    if (ch->client->exec_reader && ids)
        memcpy(ch->client->exec_context, ids->security.context, sizeof ch->client->exec_context);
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
        if (rc) {
            retire(d, ch);
        }
    }
    pacha_sys_fd_close(caller);
    return rc;
}

static int duplicate_handle(struct dispatcher *d, const struct channel *ch,
                            struct filed_client *target, uint64_t *handle)
{
    struct filed_client *source = ch->client;
    if (source == target) {
        kb2_fs_request_t request = {
            .opcode = KB2_FILESYSTEM_OP_DUP,
            .handle = ch->file.handle,
        };
        kb2_fs_response_t reply;
        int error = filed_storage_request(d->rt, &request, NULL, 0, &reply, NULL, 0);
        if (!error) {
            *handle = reply.handle;
        }
        return error;
    }

    kb2_fs_request_t request = {
        .opcode = KB2_FILESYSTEM_OP_TRANSFER_DUP,
        .client = source->id,
        .credential_generation = source->credential_generation,
        .handle = ch->file.handle,
        .second_handle = target->id,
    };

    kb2_fs_response_t reply;
    int error = filed_owner_control(d->rt, &request, NULL, KB2_FILESYSTEM_REQUEST_SIZE, &reply);
    if (error) {
        return error;
    }

    *handle = reply.handle;
    return 0;
}

static int connect_file(struct dispatcher *d, struct filed_client *client,
                        struct ipc_inbox *box, const struct channel *source, size_t requested,
                        const struct file_inline_open *open, uint64_t adopt_handle)
{
    if (requested && (source || (client && !client->exec_reader))) {
        return -EPERM;
    }

    if (requested && requested != FILE_IMAGE_WINDOW) {
        return -EINVAL;
    }
    /* open は先にストレージ側で成否を確定し、-ENOENT 等ではチャネル対・
     * 共有メモリ窓・監視登録のカーネル操作を一切行わない。 */
    struct filed_file opened = {0};
    if (open) {
        d->rt->actor = client;
        int open_rc = filed_open_path(d->rt, &opened, open->request, (const char *)open->path);
        d->rt->actor = NULL;
        if (open_rc) {
            return open_rc;
        }
    }
    size_t bytes = requested ? requested : FILE_WINDOW;
    struct channel *ch = calloc(1, sizeof *ch);
    if (!ch) {
        if (opened.opened) {
            d->rt->actor = client;
            filed_file_close(d->rt, &opened);
            d->rt->actor = NULL;
        }
        return -ENOMEM;
    }
    struct pacha_pair pair;
    int rc = ipc_pair(1, PACHA_R_CALL | PACHA_R_TRANSFER, PACHA_R_RECV | PACHA_R_WAIT, &pair);
    if (rc) {
        if (opened.opened) {
            d->rt->actor = client;
            filed_file_close(d->rt, &opened);
            d->rt->actor = NULL;
        }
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
        if (opened.opened) {
            d->rt->actor = client;
            filed_file_close(d->rt, &opened);
            d->rt->actor = NULL;
        }
        file_unmap_window(ch->file.window, ch->file.window_size);
        if (fd >= 0) {
            pacha_sys_fd_close(fd);
        }
        pacha_sys_fd_close(pair.second);
        pacha_sys_fd_close(pair.first);
        free(ch);
        return -ENOMEM;
    } else {
        if (client) {
            ++client->open_files;
        }
        if (source) {
            rc = duplicate_handle(d, source, client, &ch->file.handle);
            if (!rc) {
                ch->file.opened = true;
                ch->file.readable = source->file.readable;
                ch->file.writable = source->file.writable;
            }
        }
        if (open) {
            ch->file.handle = opened.handle;
            ch->file.opened = opened.opened;
            ch->file.readable = opened.readable;
            ch->file.writable = opened.writable;
            ch->file.executable = opened.executable;
            if (open->request.op == FILE_EXEC) {
                struct fs_exec_request query = {.no_new_privs = open->request.no_new_privs,
                                                .interpreter = open->request.interpreter};
                memcpy(ch->file.window, &query, sizeof query);
                struct file_request attrs = {.op = FILE_EXEC_ATTRIBUTES};
                d->rt->actor = client;
                rc = filed_file_request(d->rt, &ch->file, attrs, NULL);
                d->rt->actor = NULL;
            }
        } else if (adopt_handle) {
            kb2_fs_request_t fl = {.opcode = KB2_FILESYSTEM_OP_FCNTL,
                                   .handle = adopt_handle,
                                   .flags = F_GETFL};
            kb2_fs_response_t resp;
            d->rt->actor = client;
            rc = filed_storage_request(d->rt, &fl, NULL, 0, &resp, NULL, 0);
            d->rt->actor = NULL;
            if (!rc) {
                uint64_t mode_flags = (uint64_t)resp.result;
                ch->file.handle = adopt_handle;
                ch->file.opened = true;
                ch->file.readable = (mode_flags & O_ACCMODE) != O_WRONLY &&
                                    !(mode_flags & 010000000u);
                ch->file.writable = (mode_flags & O_ACCMODE) == O_RDWR && ch->file.readable;
                ch->file.executable = false;
            }
        }
        struct pacha_message msg;
        struct file_response reply = {.handle = ch->file.handle};
        ipc_message(&msg, &reply, sizeof reply);
        /* 複製済みの端点はopen済みで、接続や資格情報の操作には使えない。 */
        uint64_t transfer = source ? PACHA_R_TRANSFER : 0;
        ipc_attach(&msg, pair.first, PACHA_R_CALL | transfer);
        ipc_attach(&msg, fd, rw | transfer);
        if (!rc) {
            rc = ipc_reply(box, &msg);
        }
        if (rc) {
            retire(d, ch);
        }
    }
    if (fd >= 0) {
        pacha_sys_fd_close(fd);
    }
    pacha_sys_fd_close(pair.first);
    return rc;
}

/* 旧登録からは新しいパスを引けなくする。ファイルは再登録のために
 * 残すが、キューは解放の応答を受け取ってから失効を通知する。 */
static int revoke(struct dispatcher *d, struct channel *issuer, uint64_t id)
{
    if (!(issuer->grants & FILE_ALLOW_IDENTITY)) {
        return -EPERM;
    }

    struct filed_client *client = filed_client_find(d->rt, id);
    if (!client) {
        return -ENOENT;
    }

    if (client->issuer != issuer->client->id) {
        return -EPERM;
    }

    client->inactive = 1;

    for (struct channel *ch = d->channels; ch; ch = ch->next) {
        if (ch->client != client || !ch->file.lane) {
            continue;
        }

        int error = filed_detach(d->rt, &ch->file);
        if (error) {
            return error;
        }
    }

    return 0;
}

/* ハンドル番号は各登録内でしか意味を持たない。旧ファイル端点と
 * 新しい受付端の両方を持つ呼出元に限り、一回だけ結び直せる。 */
static int offer_file(filed_runtime_t *rt, struct channel *ch, bool delegate)
{
    if (!ch->client || !ch->client->issuer || !ch->file.opened || ch->file.executable) {
        return -EBADF;
    }

    if (delegate) {
        /* 名前空間の外を探索できるディレクトリや特殊ファイルを渡さない。 */
        filed_storage_stat_t stat;
        int error = filed_storage_stat(rt, ch->file.handle, &stat);
        if (error) {
            return error;
        }
        if (!S_ISREG(stat.mode)) {
            return -EPERM;
        }
    }

    struct file_ticket ticket;
    if (getrandom(&ticket, sizeof ticket, 0) != sizeof ticket) {
        return -EIO;
    }

    ch->delegated = delegate;
    ch->ticket = ticket;
    memcpy(ch->file.window, &ticket, sizeof ticket);
    return 0;
}

static int bind_file(struct dispatcher *d, struct filed_client *target,
                     const struct file_ticket *ticket, uint64_t *handle,
                     struct ipc_inbox *inherit, bool accept)
{
    if (!target->issuer || (target->exec_reader && !inherit) || target->inactive) {
        return -EPERM;
    }

    if (!ticket->first && !ticket->second) {
        return -EINVAL;
    }

    struct channel *ch = d->channels;
    while (ch && memcmp(&ch->ticket, ticket, sizeof *ticket)) {
        ch = ch->next;
    }

    if (!ch || !ch->file.opened) {
        return -EBADF;
    }

    ch->ticket = (struct file_ticket){0};
    struct filed_client *source = ch->client;

    /* 通常の継承票を Capsule 間の委譲に流用させない。受信時には
     * duplicate_handle が対象登録の資格情報で security_file_receive を通す。 */
    if (ch->delegated != accept || source->rights != target->rights) {
        return -EACCES;
    }
    if (accept) {
        if (!inherit || target->exec_reader || source->inactive) {
            return -EACCES;
        }
    } else if (source->issuer != target->issuer) {
        return -EACCES;
    }

    /* exec の確定前は元の端点を変更しない。複製には専用の窓を割り当てる。 */
    if (inherit) {
        if (file_reserve_fds(PACHA_IPC_FDS + 4)) {
            return -ENFILE;
        }

        d->rt->actor = target;
        int result = connect_file(d, target, inherit, ch, 0, NULL, 0);
        d->rt->actor = NULL;
        return result;
    }

    if (source == target) {
        *handle = ch->file.handle;
        return 0;
    }

    uint64_t copy;
    int error = duplicate_handle(d, ch, target, &copy);
    if (error) {
        return error;
    }

    d->rt->actor = source;
    error = filed_storage_close(d->rt, ch->file.handle);
    d->rt->actor = NULL;

    if (error) {
        d->rt->actor = target;
        filed_storage_close(d->rt, copy);
        d->rt->actor = NULL;
        return error;
    }

    ch->client = target;
    ch->file.handle = copy;
    *handle = copy;

    ++target->open_files;
    --source->open_files;

    if (source->fd < 0 && !source->open_files) {
        return filed_client_release(d->rt, source);
    }

    return 0;
}

static int64_t handle_request(struct dispatcher *d, struct channel *ch, struct ipc_inbox *box,
                              struct file_request q, struct file_info *info)
{
    struct filed_file *file = &ch->file;
    if (q.op == FILE_CLOSE) {
        return filed_file_close(d->rt, file);
    }
    if (ch->client && ch->client->policy_reader) {
        if (q.op != FILE_POLICY_QUERY) {
            return -EPERM;
        }
        return filed_policy_query(d->rt, file->window, q.flags);
    }
    if (q.op == FILE_OFFER || q.op == FILE_DELEGATE) {
        if (q.op == FILE_DELEGATE && ch->client && ch->client->inactive) {
            return -ESTALE;
        }
        return offer_file(d->rt, ch, q.op == FILE_DELEGATE);
    }

    if (ch->client && ch->client->inactive) {
        return -ESTALE;
    }

    if (file->lane) {
        return -EBUSY;
    }

    if (ch->client && ch->client->exec_reader) {
        switch (q.op) {
        case FILE_EXEC:
        case FILE_EXEC_ATTRIBUTES:
        case FILE_PREAD:
        case FILE_STAT:
        case FILE_SNAPSHOT:
        case FILE_RX:
            break;

        default:
            return -EPERM;
        }
    }

    switch (q.op) {
    case FILE_DUP:
        if (!ch->client || !file->opened || file->executable) {
            return -EBADF;
        }
        if (file_reserve_fds(PACHA_IPC_FDS + 4)) {
            return -ENFILE;
        }
        return connect_file(d, ch->client, box, ch, 0, NULL, 0);
    case FILE_ATTACH:
        return filed_attach(d->rt, file, box);
    case FILE_SHARED:
        return filed_shared(d->rt, file, q, box);
    case FILE_RX:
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
    if (rc == PACHA_AGAIN || rc == PACHA_TIMEOUT) {
        return 0;
    }
    if (rc == PACHA_CLOSED) {
        if (ch->role != MANAGER) {
            return retire(d, ch);
        }
        d->stopping = true;
        return 0;
    }
    if (rc) {
        return rc;
    }
    struct file_request q = {0};
    struct file_response answer = {.result = -EINVAL};
    bool closing = false;
    /* 名前空間の発行端だけがさらに子を作れる。一般の利用端からは
     * 新しい資格情報も名前空間も発行しない。 */
    if (box.delivery.message.count == 1 && box.delivery.message.size == sizeof q &&
        box.delivery.reply >= 0) {
        memcpy(&q, box.delivery.message.data, sizeof q);
        answer.result = -EPERM;
        if (q.op == FILE_NAMESPACE && ch->role == CLIENT &&
            (ch->grants & FILE_ALLOW_IDENTITY) &&
            box.delivery.message.rights[0] == (PACHA_R_READ | PACHA_R_TRANSFER)) {
            if (file_reserve_fds(3)) {
                answer.result = -ENFILE;
                goto reply;
            }
            struct pacha_mapping map = {
                .source = box.delivery.message.fd[0],
                .address = 0x60000000,
                .bytes = 4096,
                .protection = PACHA_VM_READ,
                .ceiling = PACHA_VM_READ,
                .placement = PACHA_HINT,
            };
            struct pacha_value addr;
            if (!pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1},
                                      &addr, 1)) {
                answer.result = register_client(
                    d, ch->client->pid, ch->grants & ~FILE_ALLOW_SELINUX, NULL,
                    false, &box, ch, (const void *)addr.value);
                file_unmap_window((void *)addr.value, 4096);
            }
        }
    } else if (box.delivery.message.count == 1 &&
               box.delivery.message.size == sizeof(struct file_identity) &&
               box.delivery.reply >= 0) {
        struct file_identity request;
        memcpy(&request, box.delivery.message.data, sizeof request);
        if (ch->role != CLIENT || !(ch->grants & FILE_ALLOW_IDENTITY)) {
            answer.result = -EPERM;
        } else if (file_reserve_fds(3)) {
            answer.result = -ENFILE;
        } else if (request.op == FILE_DERIVE_SELINUX && !(ch->grants & FILE_ALLOW_SELINUX)) {
            answer.result = -EPERM;
        } else if ((request.op == FILE_DERIVE || request.op == FILE_DERIVE_READONLY ||
                    request.op == FILE_DERIVE_EXEC || request.op == FILE_DERIVE_SELINUX) &&
                   box.delivery.message.rights[0] == FILE_ID_READ &&
                   request.count <= FILE_GROUPS_MAX) {
            const struct file_credentials *view =
                credential_view(box.delivery.message.fd[0], request.count);
            if (!view) {
                goto reply;
            }

            struct file_credentials *ids = malloc(credential_bytes(request.count));
            if (ids) {
                memcpy(ids, view, credential_bytes(request.count));
            }

            credential_unmap(view, request.count);
            if (!ids) {
                answer.result = -ENOMEM;
            } else if (ids->count == request.count) {
                /* 通常の資格情報発行でストレージ全体の管理権を継承させない。 */
                unsigned grants = ch->grants & ~FILE_ALLOW_IDENTITY;
                if (request.op != FILE_DERIVE_SELINUX) {
                    grants &= ~FILE_ALLOW_SELINUX;
                }
                answer.result = register_client(d, ch->client->pid, grants, ids,
                                                request.op, &box, ch, NULL);
            }

            free(ids);
        }
    } else if (ch->role == CLIENT && !box.delivery.message.count && box.delivery.reply >= 0 &&
               box.delivery.message.size == sizeof(struct file_inline_open)) {
        struct file_inline_open open;
        memcpy(&open, box.delivery.message.data, sizeof open);
        bool bundle = open.request.op == FILE_EXEC_BUNDLE;
        bool exec = bundle || open.request.op == FILE_EXEC;
        if ((!exec && open.request.op != FILE_OPEN) || open.request.length > sizeof open.path ||
            (exec && (open.request.directory || open.request.no_new_privs > 1 ||
                      open.request.interpreter > 1))) {
            answer.result = -EINVAL;
        } else if (ch->client->inactive) {
            answer.result = -ESTALE;
        } else if (exec != ch->client->exec_reader || ch->client->policy_reader) {
            answer.result = -EPERM;
        } else if (file_reserve_fds(PACHA_IPC_FDS + 4)) {
            answer.result = -ENFILE;
        } else if (bundle) {
            d->rt->actor = ch->client;
            int rc_bundle = filed_exec_bundle(d->rt, &open, &box);
            d->rt->actor = NULL;
            if (box.delivery.reply >= 0) {
                struct file_exec_bundle_reply err = {.result = rc_bundle ? rc_bundle : -EIO};
                struct pacha_message reply_msg;
                ipc_message(&reply_msg, &err, sizeof err);
                ipc_reply(&box, &reply_msg);
            }
            answer.result = 0;
        } else {
            answer.result = connect_file(d, ch->client, &box, NULL, exec ? FILE_IMAGE_WINDOW : 0,
                                         &open, 0);
        }
    } else if (!box.delivery.message.count && box.delivery.message.size == sizeof q &&
               box.delivery.reply >= 0) {
        memcpy(&q, box.delivery.message.data, sizeof q);
        if (ch->role == FILE_HANDLE) {
            d->rt->actor = ch->client;
            closing = q.op == FILE_CLOSE;
            answer.result = handle_request(d, ch, &box, q, &answer.info);
            if (q.op == FILE_OPEN && !answer.result) {
                answer.handle = ch->file.handle;
            }
            d->rt->actor = NULL;
        } else if (ch->client && ch->client->inactive) {
            answer.result = -ESTALE;
        } else if (ch->role == CLIENT && q.op == FILE_REVOKE) {
            answer.result = revoke(d, ch, q.directory);
        } else if (ch->role == CLIENT &&
                   (q.op == FILE_REBIND || q.op == FILE_INHERIT || q.op == FILE_ACCEPT)) {
            struct ipc_inbox *inherit = q.op == FILE_REBIND ? NULL : &box;
            answer.result = bind_file(d, ch->client, &q.ticket, &answer.handle, inherit,
                                      q.op == FILE_ACCEPT);
        } else if (file_reserve_fds(PACHA_IPC_FDS + 4)) {
            answer.result = -ENFILE;
        } else if (q.op == FILE_CONNECT) {
            answer.result = connect_file(d, ch->client, &box, NULL, q.length, NULL, 0);
        } else if (q.op == FILE_ADOPT) {
            if (ch->role != CLIENT || !q.directory || ch->client->exec_reader ||
                ch->client->policy_reader) {
                answer.result = -EPERM;
            } else {
                answer.result = connect_file(d, ch->client, &box, NULL, 0, NULL, q.directory);
            }
        } else if (q.op == FILE_RX || q.op == FILE_SNAPSHOT) {
            if (ch->role != CLIENT || !q.directory || ch->client->exec_reader ||
                ch->client->policy_reader) {
                answer.result = -EPERM;
            } else {
                struct filed_file tmp = {.opened = 1, .readable = 1, .handle = q.directory};
                d->rt->actor = ch->client;
                answer.result = filed_snapshot(d->rt, &tmp, q, &box);
                d->rt->actor = NULL;
            }
        } else if (q.op == FILE_REGISTER) {
            answer.result = ch->role == MANAGER ? register_client(d, q.offset, q.flags, NULL,
                                                                  false, &box, NULL, NULL)
                                                : -EPERM;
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
    if (file_reserve_fds(PACHA_IPC_FDS + 2)) {
        return -ENFILE;
    }
    struct dispatcher d = {.rt = rt};
    d.set = pacha_sys_wait_bind(
        (struct pacha_create){PACHA_NO_FD, 0, PACHA_R_CONTROL | PACHA_R_WAIT});
    if (d.set < 0) {
        return d.set;
    }
    struct channel *manager = calloc(1, sizeof *manager);
    int rc = -ENOMEM;
    if (manager) {
        manager->fd = rt->client_endpoint_fd;
        manager->role = MANAGER;
        rc = subscribe(&d, manager);
        if (rc) {
            free(manager);
        }
    }
    if (!rc)
        rc = rx_start(rt);
    if (!rc) {
        rc = capsule_ready();
    }
    while (!rc && !d.stopping) {
        struct pacha_event events[PACHA_BATCH];
        int n = pacha_sys_wait_next(d.set, (struct pacha_value){PACHA_FOREVER}, events,
                                    PACHA_BATCH);
        if (n < 0) {
            rc = n;
            break;
        }
        for (int i = 0; i < n && !rc && !d.stopping; ++i) {
            rx_lock(rt);
            rc = dispatch(&d, (struct channel *)(uintptr_t)events[i].cookie);
            /* 管理要求の成否が曖昧になった世代では残りの要求も処理できない。 */
            if (!rt->storage_generation) {
                rc = -EIO;
            }
            rx_unlock(rt);
        }
    }
    rx_stop(rt);
    while (d.channels) {
        int error = retire(&d, d.channels);
        if (!rc) {
            rc = error;
        }
    }
    pacha_sys_fd_close(d.set);
    return rc;
}
