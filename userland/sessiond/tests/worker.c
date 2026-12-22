#include <pacha/capsule.h>
#include <pacha/channel.h>

/* 一度応答して終了し、必須サービスの脱落を発生させる。 */
int main(void)
{
    if (capsule_ready()) return 1;
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {0, 0, PACHA_FOREVER};
    if (ipc_receive(5, limit, &box)) return 2;
    struct pacha_message reply = {0};
    if (ipc_reply(&box, &reply)) return 3;
    ipc_release(&box);
    return 0;
}
