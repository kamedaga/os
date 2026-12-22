#include "../../filed/include/filed/derive.h"
#include <pacha/capsule.h>

int main(void)
{
    /* 利用端から資格情報を再発行できないことも確認する。 */
    if (file_derive(7, &(struct file_credentials){0}) != -EPERM) return 1;
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_message request;
    ipc_message(&request, "?", 1);
    struct pacha_receive limit = {1, 0, PACHA_FOREVER};
    if (ipc_call(6, &request, limit, &box) || box.delivery.message.size != 1 ||
        box.delivery.message.data[0] != '!') return 1;
    ipc_release(&box);
    if (capsule_ready()) return 1;
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 1;
}
