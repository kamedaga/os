#include <pacha/channel.h>
#include <pacha/capsule.h>
#include <stdio.h>
#include <string.h>

extern const unsigned char service[];
extern const unsigned char service_end[];
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "Check failed at line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int run(void)
{
    struct pacha_system_info system;
    CHECK(pacha_sys_system_info(&system) == 0);
    struct capsule_spec spec = {
        .name = "echo", .elf = service, .size = (uintptr_t)service_end - (uintptr_t)service,
        .cpu = system.cpus - 1,
    };
    struct capsule_task child = CAPSULE_TASK_INIT;
    struct pacha_pair pair;
    uint64_t client = PACHA_R_CALL | PACHA_R_SEND | PACHA_R_WAIT | PACHA_R_TRANSFER | PACHA_R_INSPECT;
    uint64_t server = PACHA_R_RECV | PACHA_R_SEND;
    CHECK(ipc_pair(4, client, server | PACHA_R_TRANSFER, &pair) == 0);
    CHECK(capsule_grant(&spec, pair.second, 3, server) == PACHA_INVALID);
    CHECK(capsule_grant(&spec, pair.second, 4, server) == 0);
    CHECK(capsule_grant(&spec, pair.second, 4, server) == PACHA_BUSY);
    struct capsule_spec broken = spec;
    broken.size = 1;
    int error = capsule_task_spawn(&broken, &child);
    if (error == PACHA_DENIED) {
        puts("Spawn denied");
        CHECK(pacha_sys_fd_close(pair.first) == 0 && pacha_sys_fd_close(pair.second) == 0);
        return 0;
    }
    CHECK(error == PACHA_INVALID && child.task == PACHA_NO_FD);
    /* 全セグメント配置後にスタックの名前欄で失敗させ、部分的な写像も回収させる。 */
    char oversized[257];
    memset(oversized, 'x', sizeof oversized - 1);
    oversized[sizeof oversized - 1] = 0;
    broken = spec;
    broken.name = oversized;
    CHECK(capsule_task_spawn(&broken, &child) == PACHA_LIMIT);
    broken = spec;
    broken.files[0].rights |= PACHA_R_CALL;
    CHECK(capsule_task_spawn(&broken, &child) == PACHA_DENIED);
    CHECK(capsule_task_spawn(&spec, &child) == 0);
    CHECK(capsule_task_spawn(&spec, &child) == PACHA_BUSY);
    int result = 0;
    CHECK(capsule_task_wait(&child, 0, &result) == PACHA_AGAIN);
    CHECK(capsule_task_terminate(&child, 41) == 0);
    CHECK(capsule_task_wait(&child, PACHA_FOREVER, &result) == 0 && result == 41);
    CHECK(capsule_task_close(&child) == 0);
    CHECK(capsule_task_spawn(&spec, &child) == 0);
    CHECK(pacha_sys_fd_close(pair.second) == 0);
    puts("Service started");
    fflush(stdout);

    struct pacha_message request;
    CHECK(ipc_message(&request, "ping", PACHA_IPC_BYTES + 1) == PACHA_LIMIT);
    CHECK(ipc_message(&request, "ping", 4) == 0);
    CHECK(ipc_attach(&request, pair.first, PACHA_R_INSPECT | PACHA_R_TRANSFER) == 0);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, 1, PACHA_FOREVER};
    error = ipc_call(pair.first, &request, limit, &box);
    if (error) {
        struct pacha_task_info status = {0};
        capsule_task_inspect(&child, &status);
        fprintf(stderr, "Call failed: %d, child state %u result %d\n", error, status.state, status.result);
        return 1;
    }
    CHECK(box.delivery.flags == PACHA_DELIVERED);
    CHECK(box.delivery.message.size == 4 && !memcmp(box.delivery.message.data, "pong", 4));
    int fd = ipc_detach(&box, 0);
    CHECK(fd >= 0 && ipc_detach(&box, 0) == PACHA_BAD_FD);
    ipc_release(&box);
    struct pacha_fd_info info;
    CHECK(pacha_sys_fd_inspect(fd, &info) == 0);
    CHECK(info.type == PACHA_ENDPOINT && info.rights == PACHA_R_INSPECT);
    CHECK(ipc_send(fd, &request) == PACHA_DENIED);
    CHECK(pacha_sys_fd_close(fd) == 0);
    uint64_t bits;
    CHECK(ipc_take(pair.first, 5, PACHA_FOREVER, &bits) == 0 && bits == 5);
    CHECK(ipc_message(&request, "!", 1) == 0);
    CHECK(ipc_send(pair.first, &request) == 0);
    CHECK(ipc_call(pair.first, &request, limit, &box) == 0);
    CHECK(box.delivery.message.size == 2 && !memcmp(box.delivery.message.data, "ok", 2));
    ipc_release(&box);
    CHECK(ipc_call(pair.first, &request, limit, &box) == PACHA_CLOSED);
    CHECK(box.delivery.flags == PACHA_DELIVERED);
    ipc_release(&box);
    CHECK(capsule_task_wait(&child, PACHA_FOREVER, &result) == 0 && result == 73);
    CHECK(capsule_task_close(&child) == 0);
    CHECK(pacha_sys_fd_close(pair.first) == 0);
    puts("IPC and capability transfer passed");
    return 0;
}

int main(void)
{
    struct pacha_table_info before, after;
    struct pacha_value query = {0};
    CHECK(pacha_sys_fd_table(query, &before) == 0);
    CHECK(run() == 0);
    CHECK(pacha_sys_fd_table(query, &after) == 0);
    CHECK(before.free == after.free);
    puts("FD cleanup passed");
    return 0;
}
