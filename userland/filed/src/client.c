#include "../include/filed/client.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static long call(int fd, struct file_request q, struct file_info *info, struct open_file *connected)
{
    struct pacha_message msg;
    ipc_message(&msg, &q, sizeof q);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), connected ? 2 : 0, PACHA_FOREVER};
    int error = ipc_call(fd, &msg, limit, &box);
    if (error)
        return error == PACHA_CLOSED ? -EPIPE : -EIO;
    struct file_response res = {.result = -EPROTO};
    if (box.delivery.message.size == sizeof res)
        memcpy(&res, box.delivery.message.data, sizeof res);
    if (!res.result && connected) {
        if (box.delivery.message.count != 2)
            res.result = -EPROTO;
        else {
            connected->window = file_map(box.delivery.message.fd[1]);
            if (connected->window)
                connected->fd = ipc_detach(&box, 0);
            else
                res.result = -ENOMEM;
        }
    }
    if (!res.result && info)
        *info = res.info;
    ipc_release(&box);
    return res.result;
}

long file_call(struct open_file *f, struct file_request q, struct file_info *info)
{
    return call(f->fd, q, info, NULL);
}

int file_dup(struct open_file *file, struct open_file *copy)
{
    if (file_reserve_fds(2))
        return -EMFILE;
    return call(file->fd, (struct file_request){.op = FILE_DUP}, NULL, copy);
}

/* 他Taskへ送る複製は専用の窓を持つ。送信後は送信元で両FDを閉じる。
 * 送信に失敗した場合も相手の消滅をFileDが検出して回収する。 */
int file_send(struct open_file *file, int endpoint)
{
    if (file_reserve_fds(2))
        return -EMFILE;
    struct file_request q = {.op = FILE_DUP};
    struct pacha_message msg;
    ipc_message(&msg, &q, sizeof q);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), 2, PACHA_FOREVER};
    if (ipc_call(file->fd, &msg, limit, &box))
        return -EIO;
    struct file_response reply = {.result = -EPROTO};
    if (box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    int rc = reply.result < 0 ? reply.result : -EPROTO;
    if (!reply.result && box.delivery.message.count == 2) {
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
    if (box->delivery.message.count != 2)
        return -EINVAL;
    unsigned char *window = file_map(box->delivery.message.fd[1]);
    if (!window)
        return -ENOMEM;
    *file = (struct open_file){.window = window, .fd = ipc_detach(box, 0)};
    return 0;
}

int file_close(struct open_file *f)
{
    int rc = file_call(f, (struct file_request){.op = FILE_CLOSE}, NULL);
    file_unmap(f->window);
    pacha_sys_fd_close(f->fd);
    *f = (struct open_file){.fd = PACHA_NO_FD};
    return rc;
}

int file_session(int port, struct open_file *f)
{
    if (file_reserve_fds(2))
        return -EMFILE;
    return call(port, (struct file_request){.op = FILE_CONNECT}, NULL, f);
}

int file_open(
    int port, const char *path, int flags, unsigned mode, int executable, struct open_file *f)
{
    size_t n = strnlen(path, FILE_PATH_MAX);
    if (!n)
        return -ENOENT;
    if (n == FILE_PATH_MAX)
        return -ENAMETOOLONG;
    if (*path != '/')
        return -ENOTSUP;
    int rc = file_session(port, f);
    if (rc)
        return rc;
    memcpy(f->window, path, n + 1);
    struct file_request q = {
        .op = executable ? FILE_EXEC : FILE_OPEN, .length = n + 1, .flags = flags, .mode = mode};
    rc = file_call(f, q, NULL);
    if (rc)
        file_close(f);
    return rc;
}

long file_read(struct open_file *f, void *dst, size_t size, int64_t offset)
{
    if (size > FILE_WINDOW)
        size = FILE_WINDOW;
    if (!size)
        return 0;
    struct file_request q = {.op = offset < 0 ? FILE_READ : FILE_PREAD,
                             .length = size,
                             .offset = offset < 0 ? 0 : offset};
    long n = file_call(f, q, NULL);
    if (n > (long)size)
        return -EPROTO;
    if (n > 0)
        memcpy(dst, f->window, n);
    return n;
}

/* 実行用ハンドルが生きている間に全体を私有バッファへ読み切る。 */
int file_image(int port, const char *path, unsigned char **image, size_t *length)
{
    struct open_file f;
    int rc = file_open(port, path, 0, 0, 1, &f);
    if (rc)
        return rc;
    struct file_info info;
    rc = file_call(&f, (struct file_request){.op = FILE_STAT}, &info);
    if (!rc && (!info.size || info.size > PTRDIFF_MAX))
        rc = -ENOEXEC;
    unsigned char *bytes = rc ? NULL : malloc(info.size);
    if (!rc && !bytes)
        rc = -ENOMEM;
    size_t pos = 0;
    while (!rc && pos < info.size) {
        long n = file_read(&f, bytes + pos, info.size - pos, pos);
        if (n <= 0)
            rc = n ? n : -EIO;
        else
            pos += n;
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
    struct file_request request = {.op = FILE_REGISTER, .offset = subject};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), 1, PACHA_FOREVER};
    int rc = ipc_call(manager, &msg, limit, &box);
    if (rc)
        return -EIO;
    struct file_response reply = {.result = -EPROTO};
    if (box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    rc = reply.result < 0 ? (int)reply.result : -EPROTO;
    if (!reply.result && reply.client && box.delivery.message.count == 1) {
        rc = ipc_detach(&box, 0);
        if (id)
            *id = reply.client;
    }
    ipc_release(&box);
    return rc;
}

int file_register(int manager, uint32_t subject)
{
    return file_register_id(manager, subject, NULL);
}

int file_memory(struct open_file *file, struct file_request q, uint64_t *start)
{
    if (file_reserve_fds(1))
        return -EMFILE;
    if (q.op != FILE_SHARED && q.op != FILE_SNAPSHOT)
        return -EINVAL;
    struct pacha_message msg;
    ipc_message(&msg, &q, sizeof q);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), 1, PACHA_FOREVER};
    if (ipc_call(file->fd, &msg, limit, &box))
        return -EIO;
    struct file_response reply = {.result = -EPROTO};
    if (box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    int rc = reply.result < 0 ? reply.result : -EPROTO;
    if (reply.result >= 0 && !(reply.result % 4096) && box.delivery.message.count == 1) {
        *start = reply.result;
        rc = ipc_detach(&box, 0);
    }
    ipc_release(&box);
    return rc;
}
