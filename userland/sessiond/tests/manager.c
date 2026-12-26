#include "../include/client.h"
#include "../include/transport.h"
#include <errno.h>
#include <pacha/capsule.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "manager failed at %d\n", __LINE__); exit(90); } } while (0)

static uint64_t now(void)
{
    struct pacha_time time;
    CHECK(!pacha_sys_time_read((struct pacha_value){PACHA_MONOTONIC}, &time));
    return time.ns;
}

static struct session_response call(unsigned operation, uint64_t id, const char *profile)
{
    struct session_request request = {.operation = operation, .id = id};
    if (profile) {
        CHECK(strlen(profile) < sizeof request.profile);
        strcpy(request.profile, profile);
    }
    struct session_response response;
    CHECK(!session_call(5, &request, now() + 1000000000, &response));
    return response;
}

static uint64_t create(const char *name)
{
    struct session_response response = call(SESSION_CREATE, 0, name);
    CHECK(!response.status && response.state == SESSION_STARTING && response.id);
    return response.id;
}

static void await(uint64_t id, int expected)
{
    uint64_t deadline = now() + 2000000000;
    while (now() < deadline) {
        struct session_response response = call(SESSION_QUERY, id, NULL);
        if (response.status == PACHA_CLOSED && expected == PACHA_CLOSED) return;
        CHECK(!response.status && response.id == id);
        if (expected >= 0 && response.state == (uint32_t)expected) return;
        pacha_sys_wait_sleep((struct pacha_value){now() + 10000000});
    }
    CHECK(0);
}

static int submit_plan(int fd, unsigned size, uint64_t rights)
{
    struct cap_command cmd = {.op = CAP_COMMAND, .size = size};
    struct pacha_message request;
    CHECK(!ipc_message(&request, &cmd, sizeof cmd));
    CHECK(!ipc_attach(&request, fd, rights));
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct cap_answer), 1, now() + 1000000000};
    CHECK(!ipc_call(5, &request, limit, &box));
    CHECK(!box.delivery.message.count && box.delivery.message.size == sizeof(struct cap_answer));
    struct cap_answer answer;
    memcpy(&answer, box.delivery.message.data, sizeof answer);
    ipc_release(&box);
    CHECK(!answer.id);
    return answer.status;
}

/* 管理用の名前を入力に書いても、sessiondが保持する管理FDは公開しない。
 * 同じ名前で再要求し、失敗した環境の登録が残らないことも確認する。 */
static void denied_grants(void)
{
    struct pacha_table_info before, after;
    CHECK(!pacha_sys_fd_table((struct pacha_value){0}, &before));
    unsigned bytes = (sizeof(struct cap_plan) + 4096) & ~4095u;
    int fd = pacha_sys_memory_create((struct pacha_alloc){{-1, 0, CAP_BUFFER_GRANT}, bytes});
    CHECK(fd >= 0);
    struct cap_plan *plan = cap_map(fd, bytes);
    CHECK(plan);
    plan->op = CAP_CREATE;
    strcpy(plan->name, "denied");
    strcpy(plan->program, "/bin/sh");
    struct cap_image *image = plan->images;
    strcpy(image->name, "consumer");
    image->offset = (sizeof *plan + 7u) & ~7u;
    image->size = 1;
    const char *forbidden[] = {"factory", "job", "sessiond", "device", "unknown"};
    for (unsigned i = 0; i < sizeof forbidden / sizeof *forbidden; ++i) {
        strcpy(image->inputs[0], forbidden[i]);
        CHECK(submit_plan(fd, bytes, CAP_BUFFER_RIGHTS) == -EPERM);
    }
    strcpy(image->inputs[0], "consumer");
    CHECK(submit_plan(fd, bytes, CAP_BUFFER_RIGHTS) == -ELOOP);
    plan->op = CAP_LIST;
    CHECK(submit_plan(fd, bytes, CAP_BUFFER_GRANT) == -EPERM);
    CHECK(!submit_plan(fd, bytes, CAP_BUFFER_RIGHTS) && !plan->output[0]);
    cap_unmap(plan, bytes);
    CHECK(!pacha_sys_fd_close(fd));
    CHECK(!pacha_sys_fd_table((struct pacha_value){0}, &after));
    CHECK(before.free == after.free);
    fprintf(stderr, "manager: denied capability requests passed\n");
}

int main(void)
{
    denied_grants();
    CHECK(call(SESSION_CREATE, 0, "unknown").status == PACHA_INVALID);
    CHECK(call(SESSION_STOP, 999, NULL).status == PACHA_CLOSED);
    CHECK(call(SESSION_CREATE, 0, "oversized").status == PACHA_QUOTA);
    uint64_t a = create("alpha"), b = create("beta");
    CHECK(a != b);
    await(a, SESSION_RUNNING);
    await(b, SESSION_RUNNING);
    await(a, PACHA_CLOSED);

    /* 監督役の起動失敗と通知期限切れの間も既存セッションを操作できる。 */
    for (unsigned i = 0; i < 2; ++i) await(create("exhausted"), PACHA_CLOSED);
    uint64_t silent = create("silent");
    CHECK(call(SESSION_QUERY, b, NULL).state == SESSION_RUNNING);
    await(silent, PACHA_CLOSED);

    /* 準備の期限切れ、二重起動、必須サービスの終了は他の環境に影響しない。 */
    struct session_response prepared;
    CHECK(session_prepare(5, "stalled", now() + 2000000000, &prepared) == PACHA_TIMEOUT);
    int port = session_prepare(5, "private", now() + 2000000000, &prepared);
    CHECK(port >= 0);
    CHECK(call(SESSION_START, prepared.id, NULL).state == SESSION_STARTING);
    await(prepared.id, SESSION_RUNNING);
    CHECK(call(SESSION_START, prepared.id, NULL).status == PACHA_BUSY);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_message ping = {0};
    struct pacha_receive limit = {0, 0, now() + 1000000000};
    CHECK(!ipc_call(port, &ping, limit, &box));
    ipc_release(&box);
    CHECK(!pacha_sys_fd_close(port));
    await(prepared.id, PACHA_CLOSED);
    CHECK(call(SESSION_QUERY, b, NULL).state == SESSION_RUNNING);
    fprintf(stderr, "manager: private service isolation passed\n");

    /* 同じ設定の別インスタンスを残したまま、最初の方だけを終了する。 */
    uint64_t other = create("beta");
    CHECK(other != b);
    await(other, SESSION_RUNNING);
    pacha_sys_wait_sleep((struct pacha_value){now() + 500000000});
    CHECK(call(SESSION_STOP, b, NULL).state == SESSION_STOPPING);
    await(b, PACHA_CLOSED);
    CHECK(call(SESSION_STOP, b, NULL).status == PACHA_CLOSED);
    CHECK(call(SESSION_QUERY, other, NULL).state == SESSION_RUNNING);
    fprintf(stderr, "manager: dynamic sessions passed\n");
    /* 最後の監督役と未登録の子を残し、rootからsessiondごと強制停止する。 */
    CHECK(!capsule_ready());
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 1;
}
