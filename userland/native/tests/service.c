#include <pacha/channel.h>
#include <pacha/capsule.h>
#include <pachaos/start.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
enum { SERVER = 4 };

int main(int argc, char **argv)
{
    if (argc == 1 && !strcmp(argv[0], "nested")) {
        CHECK(!capsule_ready());
        pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
        return 1;
    }
    CHECK(argc == 1 && strcmp(argv[0], "echo") == 0);
    struct pacha_new_task child = {.job = PACHA_NO_FD, .create = {PACHA_NO_FD, 0, PACHA_R_MAP}};
    CHECK(pacha_sys_task_create(PACHA_LIBC_SELF, child) == PACHA_DENIED);

    struct ipc_inbox request = IPC_INBOX_INIT, next = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, 1, PACHA_FOREVER};
    CHECK(ipc_receive(SERVER, limit, &request) == 0);
    CHECK(ipc_receive(SERVER, limit, &request) == PACHA_BUSY);
    struct pacha_message response = request.delivery.message;
    CHECK(response.size == 4 && !memcmp(response.data, "ping", 4));
    CHECK(response.count == 1 && response.rights[0] == (PACHA_R_INSPECT | PACHA_R_TRANSFER));
    response.data[1] = 'o';
    response.rights[0] = PACHA_R_INSPECT;

    /* 通知を出すまで親は次の要求を送らない。返信だけ確定する場合を作る。 */
    struct pacha_receive poll = {PACHA_IPC_BYTES, 0, 0};
    CHECK(ipc_reply_receive(SERVER, &request, &response, poll, &next) == PACHA_AGAIN);
    CHECK(next.delivery.flags == PACHA_REPLIED && request.delivery.reply == PACHA_NO_FD);
    CHECK(ipc_reply(&request, &response) == PACHA_INVALID);
    ipc_release(&request);
    CHECK(ipc_notify(SERVER, 5) == 0);

    CHECK(ipc_receive(SERVER, limit, &request) == 0);
    CHECK(request.delivery.reply == PACHA_NO_FD && request.delivery.message.size == 1);
    ipc_release(&request);
    CHECK(ipc_receive(SERVER, limit, &request) == 0);
    CHECK(ipc_message(&response, "ok", 2) == 0);
    CHECK(ipc_reply(&request, &response) == 0);
    ipc_release(&request);

    /* 返信を放棄したときも送達済みであることを親側で検査する。 */
    CHECK(ipc_receive(SERVER, limit, &request) == 0);
    ipc_release(&request);
    return 73;
}
