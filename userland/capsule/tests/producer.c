#include <pacha/capsule.h>
#include <pacha/channel.h>

int main(void)
{
    if (capsule_ready()) return 1;
    for (;;) {
        struct ipc_inbox box = IPC_INBOX_INIT;
        struct pacha_receive limit = {1, 0, PACHA_FOREVER};
        if (ipc_receive(5, limit, &box)) return 1;
        struct pacha_message reply;
        ipc_message(&reply, "!", 1);
        ipc_reply(&box, &reply);
        ipc_release(&box);
    }
}
