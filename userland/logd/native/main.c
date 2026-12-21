#include <pacha/channel.h>
#include <pacha/capsule.h>
#include <unistd.h>

int main(void)
{
    const int endpoint = 5;
    if (capsule_ready()) return 1;
    struct pacha_receive limit = {PACHA_IPC_BYTES, 0, PACHA_FOREVER};
    struct ipc_inbox box = IPC_INBOX_INIT;
    for (;;) {
        if (ipc_receive(endpoint, limit, &box)) return 2;
        const struct pacha_message *m = &box.delivery.message;
        ssize_t n = write(STDERR_FILENO, m->data, m->size);
        if (box.delivery.reply >= 0) {
            struct pacha_message response = {.size = 1, .data = {n < 0 ? 0 : (uint8_t)n}};
            ipc_reply(&box, &response);
        }
        ipc_release(&box);
    }
}
