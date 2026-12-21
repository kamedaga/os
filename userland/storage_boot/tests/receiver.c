/* SPDX-License-Identifier: MIT */
#include <pacha/capsule.h>
#include "../../filed/include/filed/client.h"
#include <stdio.h>

/* このTaskにFileDの受付端は渡さない。送信元が閉じた後に複製だけで読む。 */
int main(void)
{
    if (capsule_ready())
        return 1;
    struct ipc_inbox box = IPC_INBOX_INIT;
    if (ipc_receive(5, (struct pacha_receive){0, 2, PACHA_FOREVER}, &box))
        return 1;
    struct open_file file;
    int rc = file_import(&box, &file);
    ipc_release(&box);
    if (rc || ipc_receive(5, (struct pacha_receive){0, 0, PACHA_FOREVER}, &box))
        return 1;
    char first;
    if (file_read(&file, &first, 1, 0) != 1 || first != 'n' || file_close(&file))
        return 1;
    fprintf(stderr, "receiver: FileD transfer passed\n");
    struct pacha_message ack;
    ipc_message(&ack, NULL, 0);
    if (ipc_reply(&box, &ack))
        return 1;
    ipc_release(&box);
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 0;
}
