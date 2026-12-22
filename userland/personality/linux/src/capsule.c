#include "descriptors.h"
#include "../../../filed/include/filed/client.h"
#include "../../../sessiond/include/transport.h"
#include <errno.h>

int __pacha_files_export(int, struct ipc_inbox *, uint64_t *);

/* 委譲には独立した FileD 端点を使う。起動失敗時はこの端点を閉じると
 * 未使用の票も失効し、送信元のファイルはそのまま使える。 */
static int offer(struct cap_plan *plan, struct open_file *copy)
{
    int native = native_file(plan->guest_fd);
    if (native < 3 || description_for(plan->guest_fd)) {
        return -EBADF;
    }
    struct ipc_inbox box = IPC_INBOX_INIT;
    uint64_t handle;
    int error = __pacha_files_export(native, &box, &handle);
    if (!error) {
        error = file_import(&box, copy);
    }
    ipc_release(&box);
    if (error) {
        return error;
    }

    error = file_call(copy, (struct file_request){.op = FILE_DELEGATE}, NULL);
    if (!error) {
        memcpy(&plan->ticket, copy->window, sizeof plan->ticket);
    }
    return error;
}

/* 管理端は監督側だけが持つ。要求ごとの返信先で前景の終了を待つ。 */
static int submit(int memory, size_t bytes, int completion)
{
    struct cap_command command = {CAP_COMMAND, bytes};
    struct pacha_message request;
    ipc_message(&request, &command, sizeof command);
    ipc_attach(&request, memory, CAP_BUFFER_GRANT);
    ipc_attach(&request, completion, CAP_RESULT_GRANT);

    struct lprs_response response = {.result = -EIO};
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof response, 0, PACHA_FOREVER};
    int error = ipc_call(job_port(), &request, limit, &box);
    if (!error && box.delivery.message.size == sizeof response) {
        memcpy(&response, box.delivery.message.data, sizeof response);
    }
    ipc_release(&box);
    return response.result;
}

/* 書き手が直後に終了してもパイプには結果が残る。
 * 応答前の切断は EOF となり、成功と区別できる。 */
static int await_result(int fd)
{
    _Alignas(8) struct pacha_watch watch = {fd, PACHA_READABLE | PACHA_PEER_CLOSED};
    struct pacha_once wait = {{(uintptr_t)&watch, 1}, PACHA_FOREVER};
    int ready;
    do {
        ready = pacha_sys_wait_once(wait);
    } while (ready == PACHA_AGAIN);
    if (ready < 0) {
        return -EIO;
    }

    struct cap_answer answer;
    struct pacha_range range = {(uintptr_t)&answer, sizeof answer};
    struct pacha_list bytes = {(uintptr_t)&range, 1};
    return pacha_sys_io_read(fd, bytes) == sizeof answer ? answer.status : -EIO;
}

static int execute(int memory, size_t bytes)
{
    struct pacha_pair pair;
    struct pacha_pair_create pipe = {
        {{-1, 0, PACHA_R_READ | PACHA_R_WAIT}, 64}, CAP_RESULT_GRANT
    };
    if (pacha_sys_io_pipe(pipe, &pair)) {
        return -EMFILE;
    }
    int error = submit(memory, bytes, pair.second);
    pacha_sys_fd_close(pair.second);
    if (!error) {
        error = await_result(pair.first);
    }
    pacha_sys_fd_close(pair.first);
    return error;
}

long capsule_command(void *data, size_t size)
{
    if (!launch_info()->control) {
        return -EPERM;
    }
    if (!data || size < sizeof(struct cap_plan) || size > CAP_MAX_BYTES) {
        return -EINVAL;
    }
    size_t bytes = (size + 4095) & ~(size_t)4095;
    struct pacha_alloc alloc = {{-1, 0, CAP_BUFFER_GRANT}, bytes};
    int fd = pacha_sys_memory_create(alloc);
    if (fd < 0) {
        return -ENOMEM;
    }

    struct cap_plan *plan = cap_map(fd, bytes);
    int rc = -ENOMEM;
    if (plan) {
        memcpy(plan, data, size);
        struct open_file copy = {.fd = -1};
        plan->ticket = (struct file_ticket){0};
        rc = plan->guest_fd ? offer(plan, &copy) : 0;
        if (!rc) {
            rc = execute(fd, bytes);
        }
        if (copy.fd >= 0) {
            file_close(&copy);
        }
        memcpy(((struct cap_plan *)data)->output, plan->output, sizeof plan->output);
        cap_unmap(plan, bytes);
    }
    pacha_sys_fd_close(fd);
    return rc;
}
