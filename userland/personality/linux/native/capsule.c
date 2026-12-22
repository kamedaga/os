#include "runtime.h"
#include "../../../sessiond/include/transport.h"
#include <errno.h>

/* 自分のsessiondへの呼出端だけを使う。ゲストの引数でネイティブFDを指定できない。 */
long capsule_command(void *data, size_t size)
{
    if (!launch_info()->control) return -EPERM;
    if (!data || size < sizeof(struct cap_plan) || size > CAP_MAX_BYTES) return -EINVAL;
    size_t bytes = (size + 4095) & ~(size_t)4095;
    struct pacha_alloc alloc = {{-1, 0, CAP_BUFFER_GRANT}, bytes};
    int fd = pacha_sys_memory_create(alloc);
    if (fd < 0) return -ENOMEM;
    struct cap_plan *plan = cap_map(fd, bytes);
    int rc = -ENOMEM;
    if (plan) {
        memcpy(plan, data, size);
        struct cap_command command = {CAP_COMMAND, bytes};
        struct pacha_message request;
        ipc_message(&request, &command, sizeof command);
        ipc_attach(&request, fd, CAP_BUFFER_GRANT);
        struct ipc_inbox box = IPC_INBOX_INIT;
        struct pacha_receive limit = {sizeof(struct cap_answer), 0, PACHA_FOREVER};
        rc = -EPERM;
        if (!ipc_call(CAP_CONTROL, &request, limit, &box) &&
            box.delivery.message.size == sizeof(struct cap_answer)) {
            struct cap_answer answer;
            memcpy(&answer, box.delivery.message.data, sizeof answer);
            memcpy(((struct cap_plan *)data)->output, plan->output, sizeof plan->output);
            rc = answer.status;
        }
        ipc_release(&box);
        cap_unmap(plan, bytes);
    }
    pacha_sys_fd_close(fd);
    return rc;
}
