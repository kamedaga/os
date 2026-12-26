#define _GNU_SOURCE
#include <fcntl.h>
#include "../include/filed/client.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static long send_request(int fd, struct file_request q, const char *path, struct file_info *info,
                         struct open_file *connected, uint64_t *handle)
{
    struct pacha_message msg;
    if (path) {
        struct file_inline_open open = {.request = q};
        if (q.length > sizeof open.path) return -ENAMETOOLONG;
        memcpy(open.path, path, q.length);
        ipc_message(&msg, &open, sizeof open);
    } else {
        ipc_message(&msg, &q, sizeof q);
    }
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), connected ? 2 : 0,
                                  PACHA_FOREVER};
    int error = ipc_call(fd, &msg, limit, &box);
    if (error) {
        return error == PACHA_CLOSED ? -EPIPE : -EIO;
    }
    struct file_response res = {.result = -EPROTO};
    if (box.delivery.message.size == sizeof res) {
        memcpy(&res, box.delivery.message.data, sizeof res);
    }
    if (!res.result && connected) {
        if (box.delivery.message.count != 2) {
            res.result = -EPROTO;
        } else {
            connected->handle = res.handle;
            connected->window_size = FILE_WINDOW;
            if (q.op == FILE_CONNECT && q.length) connected->window_size = q.length;
            if (q.op == FILE_EXEC) connected->window_size = FILE_IMAGE_WINDOW;
            connected->window =
                file_map_window(box.delivery.message.fd[1], connected->window_size);
            if (connected->window) {
                connected->fd = ipc_detach(&box, 0);
            } else {
                res.result = -ENOMEM;
            }
        }
    }
    if (!res.result && handle) {
        *handle = res.handle;
    }
    if (!res.result && info) {
        *info = res.info;
    }
    ipc_release(&box);
    return res.result;
}

static long call(int fd, struct file_request q, struct file_info *info,
                 struct open_file *connected, uint64_t *handle)
{
    return send_request(fd, q, NULL, info, connected, handle);
}

long file_call(struct open_file *f, struct file_request q, struct file_info *info)
{
    return call(f->fd, q, info, NULL, NULL);
}

int file_rebind(struct open_file *file, int port)
{
    struct file_request offer = {.op = FILE_OFFER};
    int error = file_call(file, offer, NULL);
    if (error) {
        return error;
    }

    struct file_request request = {.op = FILE_REBIND};
    memcpy(&request.ticket, file->window, sizeof request.ticket);

    return call(port, request, NULL, NULL, &file->handle);
}

int file_dup(struct open_file *file, struct open_file *copy)
{
    if (file_reserve_fds(2)) {
        return -EMFILE;
    }
    return call(file->fd, (struct file_request){.op = FILE_DUP}, NULL, copy, NULL);
}

/* 複製の端点と窓を一緒に渡す。呼出側は送信の成否にかかわらず受信箱を解放する。 */
static int copy_file(int port, struct file_request q, struct ipc_inbox *box, uint64_t *handle)
{
    if (file_reserve_fds(2)) {
        return -EMFILE;
    }
    struct pacha_message msg;
    ipc_message(&msg, &q, sizeof q);
    struct pacha_receive limit = {sizeof(struct file_response), 2, PACHA_FOREVER};
    if (ipc_call(port, &msg, limit, box)) {
        return -EIO;
    }
    struct file_response reply = {.result = -EPROTO};
    if (box->delivery.message.size == sizeof reply) {
        memcpy(&reply, box->delivery.message.data, sizeof reply);
    }
    if (reply.result < 0) {
        return reply.result;
    }
    if (reply.result || box->delivery.message.count != 2) {
        return -EPROTO;
    }
    *handle = reply.handle;
    return 0;
}

int file_export(struct open_file *file, struct ipc_inbox *box, uint64_t *handle)
{
    struct file_request request = {.op = FILE_DUP};
    return copy_file(file->fd, request, box, handle);
}

int file_accept(int port, struct file_ticket ticket, struct ipc_inbox *box, uint64_t *handle)
{
    struct file_request request = {.op = FILE_ACCEPT, .ticket = ticket};
    return copy_file(port, request, box, handle);
}

int file_inherit(int port, struct file_ticket ticket, struct ipc_inbox *box, uint64_t *handle)
{
    struct file_request request = {.op = FILE_INHERIT, .ticket = ticket};
    return copy_file(port, request, box, handle);
}

int file_send(struct open_file *file, int endpoint)
{
    struct ipc_inbox box = IPC_INBOX_INIT;
    uint64_t handle;
    int rc = file_export(file, &box, &handle);
    if (!rc) {
        struct pacha_message msg;
        ipc_message(&msg, NULL, 0);
        ipc_attach(&msg, box.delivery.message.fd[0], PACHA_R_CALL);
        ipc_attach(&msg, box.delivery.message.fd[1], PACHA_R_READ | PACHA_R_WRITE);
        rc = ipc_send(endpoint, &msg) ? -EIO : 0;
    }
    ipc_release(&box);
    return rc;
}

int file_import(struct ipc_inbox *box, struct open_file *file)
{
    if (box->delivery.message.count != 2) {
        return -EINVAL;
    }
    unsigned char *window = file_map(box->delivery.message.fd[1]);
    if (!window) {
        return -ENOMEM;
    }
    *file = (struct open_file){
        .window = window, .window_size = FILE_WINDOW, .fd = ipc_detach(box, 0)};
    return 0;
}

int file_close(struct open_file *f)
{
    int rc = file_call(f, (struct file_request){.op = FILE_CLOSE}, NULL);
    file_unmap_window(f->window, f->window_size);
    pacha_sys_fd_close(f->fd);
    *f = (struct open_file){.fd = PACHA_NO_FD};
    return rc;
}

int file_session(int port, struct open_file *f)
{
    if (file_reserve_fds(2)) {
        return -EMFILE;
    }
    return call(port, (struct file_request){.op = FILE_CONNECT}, NULL, f, NULL);
}

int file_adopt(int port, uint64_t handle, struct open_file *f)
{
    if (file_reserve_fds(2)) {
        return -EMFILE;
    }
    return call(port, (struct file_request){.op = FILE_ADOPT, .directory = handle}, NULL, f, NULL);
}

int file_open(int port, const char *path, int flags, unsigned mode, int executable,
              struct open_file *f)
{
    return file_openat(port, 0, path, flags, mode, executable, f);
}

static int open_path(int port, uint64_t directory, const char *path, int flags, unsigned mode,
                     unsigned mask, int executable, struct open_file *f)
{
    size_t n = strnlen(path, FILE_PATH_MAX);
    if (!n && !(executable && directory && (flags & AT_EMPTY_PATH))) {
        return -ENOENT;
    }
    if (n == FILE_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    if (*path != '/' && !directory) {
        return -ENOTSUP;
    }
    /* 実行イメージの連続読取りだけ大きい窓を使う。通常の open や
     * dup で保有する各ファイルのメモリ予算は従来どおりにする。 */
    if (file_reserve_fds(2)) {
        return -EMFILE;
    }
    struct file_request q = {.directory = directory,
                             .op = executable ? FILE_EXEC : FILE_OPEN,
                             .length = n + 1,
                             .flags = flags,
                             .mode = mode,
                             .creation_mask = mask,
                             .use_mask = mask != UINT32_MAX};
    /* 作成・切り詰めはクライアントの窓を確保してから実行する。 */
    if (!executable && mask != UINT32_MAX && !(flags & (O_CREAT | O_TRUNC | O_ACCMODE)) &&
        q.length <= sizeof(((struct file_inline_open *)0)->path)) {
        return send_request(port, q, path, NULL, f, NULL);
    }
    struct file_request connect = {.op = FILE_CONNECT,
                                   .length = executable ? FILE_IMAGE_WINDOW : 0};
    int rc = call(port, connect, NULL, f, NULL);
    if (rc) {
        return rc;
    }
    memcpy(f->window, path, n + 1);
    rc = call(f->fd, q, NULL, NULL, &f->handle);
    if (rc) {
        file_close(f);
    }
    return rc;
}

int file_openat(int port, uint64_t directory, const char *path, int flags, unsigned mode,
                int executable, struct open_file *f)
{
    return open_path(port, directory, path, flags, mode, UINT32_MAX, executable, f);
}

int file_exec_inline(int port, const char *path, unsigned flags, unsigned no_new_privs,
                     unsigned interpreter, struct open_file *file)
{
    size_t capacity = sizeof(((struct file_inline_open *)0)->path);
    size_t length = strnlen(path, capacity);
    if (length == capacity) return -ENAMETOOLONG;
    if (file_reserve_fds(2)) return -EMFILE;
    struct file_request request = {.op = FILE_EXEC, .length = length + 1, .flags = flags,
                                   .no_new_privs = no_new_privs, .interpreter = interpreter};
    return send_request(port, request, path, NULL, file, NULL);
}

int file_exec_bundle(int port, const char *path, unsigned flags, unsigned no_new_privs,
                     unsigned interpreter, struct file_exec_bundle_reply *out,
                     int *snap_fd, int *rx_fd)
{
    *snap_fd = PACHA_NO_FD;
    *rx_fd = PACHA_NO_FD;
    size_t capacity = sizeof(((struct file_inline_open *)0)->path);
    size_t length = strnlen(path, capacity);
    if (length == capacity) return -ENAMETOOLONG;
    if (file_reserve_fds(2)) return -EMFILE;
    struct file_inline_open open = {
        .request = {.op = FILE_EXEC_BUNDLE, .length = length + 1, .flags = flags,
                    .no_new_privs = no_new_privs, .interpreter = interpreter},
    };
    memcpy(open.path, path, length + 1);
    struct pacha_message msg;
    ipc_message(&msg, &open, sizeof open);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof *out, 2, PACHA_FOREVER};
    int error = ipc_call(port, &msg, limit, &box);
    if (error) {
        return error == PACHA_CLOSED ? -EPIPE : -EIO;
    }
    struct file_exec_bundle_reply reply = {.result = -EPROTO};
    if (box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }
    int rc = reply.result < 0 ? reply.result : -EPROTO;
    if (!reply.result &&
        (box.delivery.message.count == 1 || box.delivery.message.count == 2)) {
        *snap_fd = ipc_detach(&box, 0);
        if (box.delivery.message.count == 2) {
            *rx_fd = ipc_detach(&box, 1);
        }
        *out = reply;
        rc = 0;
    }
    ipc_release(&box);
    return rc;
}

int file_openat_mask(int port, uint64_t directory, const char *path, int flags, unsigned mode,
                     unsigned mask, struct open_file *f)
{
    return open_path(port, directory, path, flags, mode, mask, 0, f);
}

long file_read(struct open_file *f, void *dst, size_t size, int64_t offset)
{
    if (size > f->window_size) {
        size = f->window_size;
    }
    if (!size) {
        return 0;
    }
    struct file_request q = {.op = offset < 0 ? FILE_READ : FILE_PREAD,
                             .length = size,
                             .offset = offset < 0 ? 0 : offset};
    long n = file_call(f, q, NULL);
    if (n > (long)size) {
        return -EPROTO;
    }
    if (n > 0) {
        memcpy(dst, f->window, n);
    }
    return n;
}

/* 実行用ハンドルが生きている間に全体を私有バッファへ読み切る。 */
int file_image(int port, const char *path, unsigned char **image, size_t *length)
{
    struct open_file f;
    int rc = file_open(port, path, 0, 0, 1, &f);
    if (rc) {
        return rc;
    }
    struct file_info info;
    rc = file_call(&f, (struct file_request){.op = FILE_STAT}, &info);
    if (!rc && (!info.size || info.size > PTRDIFF_MAX)) {
        rc = -ENOEXEC;
    }
    unsigned char *bytes = rc ? NULL : malloc(info.size);
    if (!rc && !bytes) {
        rc = -ENOMEM;
    }
    size_t pos = 0;
    while (!rc && pos < info.size) {
        long n = file_read(&f, bytes + pos, info.size - pos, pos);
        if (n <= 0) {
            rc = n ? n : -EIO;
        } else {
            pos += n;
        }
    }
    int closed = file_close(&f);
    if (rc || closed) {
        free(bytes);
        return rc ? rc : closed;
    }
    *image = bytes;
    *length = pos;
    return 0;
}

/* 子にはこの呼出端だけを委譲する。管理端はrootに残す。 */
int file_register_id(int manager, uint32_t subject, uint64_t *id)
{
    return file_register_with(manager, subject, 0, id);
}

int file_register_with(int manager, uint32_t subject, unsigned rights, uint64_t *id)
{
    struct file_request request = {.op = FILE_REGISTER, .offset = subject, .flags = rights};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), 1, PACHA_FOREVER};
    int rc = ipc_call(manager, &msg, limit, &box);
    if (rc) {
        return -EIO;
    }
    struct file_response reply = {.result = -EPROTO};
    if (box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }
    rc = reply.result < 0 ? (int)reply.result : -EPROTO;
    if (!reply.result && reply.client && box.delivery.message.count == 1) {
        rc = ipc_detach(&box, 0);
        if (id) {
            *id = reply.client;
        }
    }
    ipc_release(&box);
    return rc;
}

int file_register(int manager, uint32_t subject)
{
    return file_register_id(manager, subject, NULL);
}

int file_memory_handle(int port, uint64_t handle, struct file_request q,
                       uint64_t *start, uint64_t *backed)
{
    if (file_reserve_fds(1)) {
        return -EMFILE;
    }
    if (q.op != FILE_SHARED && q.op != FILE_SNAPSHOT) {
        return -EINVAL;
    }
    q.directory = handle;
    struct pacha_message msg;
    ipc_message(&msg, &q, sizeof q);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), 1, PACHA_FOREVER};
    if (ipc_call(port, &msg, limit, &box)) {
        return -EIO;
    }
    struct file_response reply = {.result = -EPROTO};
    if (box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }
    int rc = reply.result < 0 ? reply.result : -EPROTO;
    if (reply.result >= 0 && !(reply.result % 4096) && box.delivery.message.count == 1) {
        *start = reply.result;
        *backed = reply.info.size;
        rc = ipc_detach(&box, 0);
    }
    ipc_release(&box);
    return rc;
}

int file_memory(struct open_file *file, struct file_request q, uint64_t *start, uint64_t *backed)
{
    return file_memory_handle(file->fd, 0, q, start, backed);
}

/* FILE_RX は検査範囲と一致する実行コードのFDを一つ返す。 */
int file_code_handle(int port, uint64_t handle, long offset, size_t length)
{
    if (length > UINT32_MAX)
        return -E2BIG;
    if (file_reserve_fds(1))
        return -EMFILE;

    struct file_request request = {
        .op = FILE_RX, .offset = offset, .length = length, .directory = handle};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), 1, PACHA_FOREVER};
    if (ipc_call(port, &msg, limit, &box))
        return -EIO;

    struct file_response reply = {.result = -EPROTO};
    if (box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    int rc = reply.result < 0 ? reply.result : -EPROTO;
    if (!reply.result && reply.info.size == length &&
        box.delivery.message.count == 1)
        rc = ipc_detach(&box, 0);
    ipc_release(&box);
    return rc;
}

int file_code(struct open_file *file, long offset, size_t length)
{
    return file_code_handle(file->fd, 0, offset, length);
}
