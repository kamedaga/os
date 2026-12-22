#include "../../sessiond/include/boot.h"
#include <pacha/capsule.h>
#include <stdio.h>
#include <string.h>

extern const unsigned char service[];
extern const unsigned char service_end[];
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "Check failed at line %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* 外側の終了だけで孫まで停止する。兄弟の環境には波及しない。 */
static int nested(void)
{
    struct capsule_placement root = {SESSIONS_JOB, SESSIONS_POOL};
    struct capsule outer = CAPSULE_INIT, inner = CAPSULE_INIT, sibling = CAPSULE_INIT;
    struct pacha_budget limit = {8 << 20, 1024};
    CHECK(!capsule_create(&outer, root, limit));
    CHECK(!capsule_create(&sibling, root, limit));
    CHECK(capsule_destroy(&outer) == PACHA_BUSY);
    CHECK(capsule_create(&inner, outer.placement, (struct pacha_budget){4096, 1025}) == PACHA_QUOTA);
    CHECK(!capsule_create(&inner, outer.placement, (struct pacha_budget){4 << 20, 512}));

    struct capsule_service instance = CAPSULE_SERVICE_INIT;
    struct capsule_spec spec = {
        .name = "nested", .elf = service, .size = (uintptr_t)service_end - (uintptr_t)service,
        .placement = &inner.placement,
    };
    struct capsule_port ports[] = {
        {5, 1, PACHA_R_CALL, PACHA_R_RECV}, {5, 1, PACHA_R_CALL, PACHA_R_RECV},
    };
    int clients[] = {-1, -1};
    CHECK(capsule_service_start(&instance, &spec, ports, clients, 2) == PACHA_BUSY);
    CHECK(clients[0] == -1 && clients[1] == -1);
    CHECK(!capsule_service_start(&instance, &spec, ports, clients, 1));
    _Alignas(8) struct pacha_watch watches[] = {
        {instance.ready, PACHA_READABLE}, {instance.child.task, PACHA_EXITED},
    };
    CHECK(pacha_sys_wait_once((struct pacha_once){{(uintptr_t)watches, 2}, PACHA_FOREVER}) >= 0);
    CHECK(!capsule_service_ready(&instance));
    struct pacha_job_info info;
    CHECK(!pacha_sys_job_query(inner.placement.job, &info) && info.tasks == 1);
    CHECK(!capsule_terminate(&outer, 0));
    CHECK(!capsule_wait(&outer, PACHA_FOREVER));
    CHECK(!capsule_wait(&inner, 0));
    CHECK(!pacha_sys_job_query(sibling.placement.job, &info) && info.state == PACHA_JOB_ACTIVE);
    CHECK(!capsule_service_close(&instance));
    CHECK(!pacha_sys_fd_close(clients[0]));
    CHECK(!capsule_destroy(&inner));
    CHECK(!capsule_destroy(&outer));
    CHECK(!capsule_terminate(&sibling, 0));
    CHECK(!capsule_wait(&sibling, PACHA_FOREVER));
    CHECK(!capsule_destroy(&sibling));
    puts("Nested Capsule cleanup passed");
    return 0;
}

int main(void)
{
    struct pacha_table_info before, after;
    CHECK(!pacha_sys_fd_table((struct pacha_value){32}, &before));
    CHECK(!nested());
    CHECK(!pacha_sys_fd_table((struct pacha_value){0}, &after));
    CHECK(before.free == after.free);
    CHECK(!capsule_ready());
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 1;
}
