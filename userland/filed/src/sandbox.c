#include <stdbool.h>
#include "../include/filed/derive.h"
#include <pacha/capsule.h>
#include "../../sessiond/include/policy.h"
#include "../../../kobox2/linux-sandbox/kobox/boot/fs_layout.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int issue(int port, struct pacha_message *msg, uint64_t *registered)
{
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct file_response reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 1, PACHA_FOREVER};
    if (!ipc_call(port, msg, limit, &box) && box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    int fd = -EIO;
    if (reply.result < 0) {
        fd = reply.result;
    } else if (box.delivery.message.count == 1) {
        fd = ipc_detach(&box, 0);
        if (registered) {
            *registered = reply.client;
        }
    }

    ipc_release(&box);
    return fd;
}

/* 一度だけ名前空間を作る。資格情報を変更しても同じマウントを共有する。 */
static int create_view(void)
{
    _Static_assert(sizeof(struct fs_layout) <= 4096, "Mount plan is too large");
    int fd = pacha_sys_memory_create((struct pacha_alloc){
        {-1, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER}, 4096});
    if (fd < 0) return -ENOMEM;
    void *page = file_map_window(fd, 4096);
    int result = -ENOMEM;
    if (page) {
        memcpy(page, (const void *)POLICY_ADDRESS, sizeof(struct fs_layout));
        file_unmap_window(page, 4096);
        struct file_request request = {.op = FILE_NAMESPACE};
        struct pacha_message msg;
        ipc_message(&msg, &request, sizeof request);
        ipc_attach(&msg, fd, PACHA_R_READ | PACHA_R_TRANSFER);
        result = issue(POLICY_INPUT, &msg, NULL);
    }
    pacha_sys_fd_close(fd);
    return result;
}

/* 孫の作成もこの発行端から派生する。親への端点は初期化後に閉じる。 */
static void derive(int issuer, struct ipc_inbox *in)
{
    struct pacha_message *msg = &in->delivery.message;
    unsigned op = 0;
    if (msg->size >= sizeof op) {
        memcpy(&op, msg->data, sizeof op);
    }

    int fd = -1;
    struct file_response result = {.result = -EPERM};

    if (op == FILE_REVOKE && msg->size == sizeof(struct file_request) && !msg->count) {
        struct file_request request;
        memcpy(&request, msg->data, sizeof request);
        result.result = file_revoke(issuer, request.directory);
    } else if (msg->count == 1 && msg->rights[0] == FILE_ID_READ) {
        bool identity = msg->size == sizeof(struct file_identity) &&
                        (op == FILE_DERIVE || op == FILE_DERIVE_READONLY ||
                         op == FILE_DERIVE_EXEC);
        bool mount = op == FILE_NAMESPACE && msg->size == sizeof(struct file_request);

        if (identity || mount) {
            fd = issue(issuer, msg, &result.client);
            result.result = fd < 0 ? fd : 0;
        }
    }

    struct pacha_message reply;
    ipc_message(&reply, &result, sizeof result);
    if (fd >= 0) ipc_attach(&reply, fd, PACHA_R_CALL | PACHA_R_TRANSFER);
    ipc_reply(in, &reply);
    if (fd >= 0) pacha_sys_fd_close(fd);
}

int main(void)
{
    int issuer = create_view();
    pacha_sys_fd_close(POLICY_INPUT);
    if (issuer < 0) {
        fprintf(stderr, "filed: mount namespace failed (%d)\n", issuer);
        return -issuer;
    }
    if (capsule_ready()) return 1;
    for (;;) {
        struct ipc_inbox in = IPC_INBOX_INIT;
        struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, PACHA_FOREVER};
        int rc = ipc_receive(POLICY_OUTPUT, limit, &in);
        if (rc) return rc != PACHA_CLOSED;
        if (in.delivery.reply >= 0) derive(issuer, &in);
        ipc_release(&in);
    }
}
