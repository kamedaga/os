#include "../include/client.h"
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

int main(void)
{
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
