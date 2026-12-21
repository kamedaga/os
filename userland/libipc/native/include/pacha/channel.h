#ifndef PACHA_CHANNEL_H
#define PACHA_CHANNEL_H
#include <pacha/native.h>

/* 送信側のFDは借用する。送達で相手に複製されても元のFDは閉じない。 */
int ipc_message(struct pacha_message *message, const void *data, size_t size);
int ipc_attach(struct pacha_message *message, int fd, uint64_t rights);
int ipc_pair(unsigned capacity, uint64_t first, uint64_t second, struct pacha_pair *out);
int ipc_send(int endpoint, const struct pacha_message *message);

/* 受信したFDと返信権は受信箱が所有する。値コピーは禁止。
 * 再使用前にipc_releaseする。取り出したFDだけは呼出側が閉じる。 */
struct ipc_inbox {
    struct pacha_delivery delivery;
    int occupied;
};
#define IPC_INBOX_INIT {0}

int ipc_detach(struct ipc_inbox *box, unsigned index);
void ipc_release(struct ipc_inbox *box);

/* deadlineは単調時計の絶対ns。0はポーリング、PACHA_FOREVERは無期限。
 * 失敗時もdelivery.flagsを確認する。DELIVERED後の要求は再送しない。 */
int ipc_call(int endpoint, const struct pacha_message *request,
             struct pacha_receive limit, struct ipc_inbox *box);
int ipc_receive(int endpoint, struct pacha_receive limit, struct ipc_inbox *box);
int ipc_reply(struct ipc_inbox *request, const struct pacha_message *response);
/* 返信と次の受信は別々に確定する。nextはrequestとは別の空の受信箱。 */
int ipc_reply_receive(int endpoint, struct ipc_inbox *request,
                      const struct pacha_message *response, struct pacha_receive limit,
                      struct ipc_inbox *next);
int ipc_notify(int endpoint, uint64_t bits);
int ipc_take(int endpoint, uint64_t mask, uint64_t deadline, uint64_t *bits);
#endif
