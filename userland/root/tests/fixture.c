#include <pacha/channel.h>
#include <pachaos/start.h>
#include <stdio.h>
#include <string.h>
#include <pacha/capsule.h>

#define REQUIRE(test) do { if (!(test)) { fprintf(stderr, "fixture error at %d\n", __LINE__); return 90; } } while (0)

static void idle(void)
{
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
}

int main(int argc, char **argv)
{
    REQUIRE(argc == 1);
    const char *name = argv[0];
    if (!strcmp(name, "early")) return 42;
    if (!strcmp(name, "silent")) {
        idle();
        return 91;
    }
    struct pacha_new_task task = {.job = PACHA_NO_FD, .create = {PACHA_NO_FD, 0, PACHA_R_MAP}};
    REQUIRE(pacha_sys_task_create(PACHA_LIBC_SELF, task) == PACHA_DENIED);
    struct pacha_receive limit = {64, 0, PACHA_FOREVER};
    struct ipc_inbox box = IPC_INBOX_INIT;
    if (!strcmp(name, "provider")) {
        REQUIRE(capsule_ready() == 0);
        REQUIRE(ipc_receive(5, limit, &box) == 0);
        REQUIRE(box.delivery.message.size == 4 && !memcmp(box.delivery.message.data, "ping", 4));
        REQUIRE(ipc_reply(&box, &box.delivery.message) == 0);
        ipc_release(&box);
        /* 利用者とその先のサービスが準備を終えてから障害を発生させる。 */
        REQUIRE(ipc_receive(5, limit, &box) == 0);
        ipc_release(&box);
        return 37;
    }
    if (!strcmp(name, "client") || !strcmp(name, "reader")) {
        struct pacha_message request;
        REQUIRE(ipc_message(&request, "ping", 4) == 0);
        REQUIRE(ipc_send(7, &request) == PACHA_DENIED);
        REQUIRE(ipc_call(7, &request, limit, &box) == 0);
        if (!strcmp(name, "client")) {
            REQUIRE(box.delivery.message.size == 4 && !memcmp(box.delivery.message.data, "ping", 4));
        } else {
            REQUIRE(box.delivery.message.size == 1 && box.delivery.message.data[0] == 4);
        }
        ipc_release(&box);
        fprintf(stderr, "fixture: rpc passed\n");
    }
    REQUIRE(capsule_ready() == 0);
    if (!strcmp(name, "leaf")) {
        struct pacha_message trigger = {.size = 1};
        REQUIRE(ipc_send(8, &trigger) == 0);
    } else if (!strcmp(name, "client")) {
        /* leafはproviderの端点を持たない。停止の連鎖はclientを経由する。 */
        REQUIRE(ipc_receive(6, limit, &box) == 0);
        ipc_release(&box);
        struct pacha_message trigger = {.size = 1};
        ipc_call(7, &trigger, limit, &box);
    }
    idle();
    return 92;
}
