#include <pacha/capsule.h>
#include <pachaos/start.h>

int capsule_service_start(struct capsule_service *service, const struct capsule_spec *spec,
                          const struct capsule_port *ports, int *clients, size_t count)
{
    if (!service || !spec || (count && (!ports || !clients))) return PACHA_INVALID;
    if (service->child.task >= 0 || service->ready >= 0) return PACHA_BUSY;
    /* 自己Taskと準備通知に各1枠を残す。呼出元の設定は再起動時にも使える。 */
    if (count > PACHA_BATCH - 2 || spec->count > PACHA_BATCH - 2 - count) return PACHA_LIMIT;
    struct capsule_spec launch = *spec;
    int factory = spec->placement ? spec->placement->factory : PACHA_NO_FD;
    struct pacha_event_create event = {
        .create = {factory, 0, PACHA_R_TRANSFER | PACHA_R_READ | PACHA_R_WAIT | PACHA_R_WRITE}
    };
    int ready = pacha_sys_io_event(event);
    if (ready < 0) return ready;
    int rc = capsule_grant(&launch, ready, PACHA_READY_FD, PACHA_R_WRITE);
    struct pacha_pair pairs[PACHA_BATCH];
    size_t made = 0;
    while (!rc && made < count) {
        const struct capsule_port *port = &ports[made];
        struct pacha_pair_create create = {
            {{factory, 0, port->client_rights}, port->capacity},
            port->server_rights | PACHA_R_TRANSFER
        };
        rc = pacha_sys_ipc_pair(create, &pairs[made]);
        if (rc) break;
        int server = pairs[made++].second;
        rc = capsule_grant(&launch, server, port->dest, port->server_rights);
    }
    if (!rc) rc = capsule_task_spawn(&launch, &service->child);

    /* 受信端を親に残すと、子の異常終了を呼出側が検出できない。 */
    for (size_t i = 0; i < made; ++i) {
        pacha_sys_fd_close(pairs[i].second);
        if (rc) pacha_sys_fd_close(pairs[i].first);
        else clients[i] = pairs[i].first;
    }
    if (rc) pacha_sys_fd_close(ready);
    else service->ready = ready;
    return rc;
}

int capsule_service_ready(struct capsule_service *service)
{
    if (!service || service->ready < 0) return PACHA_INVALID;
    uint64_t count;
    struct pacha_range data = {(uintptr_t)&count, sizeof count};
    int64_t n = pacha_sys_io_read(service->ready, (struct pacha_list){(uintptr_t)&data, 1});
    if (n < 0) return n;
    if (n != sizeof count || count != 1) return PACHA_INVALID;

    /* 終了と準備通知が重なった場合は終了を優先する。 */
    struct pacha_task_info info;
    int rc = capsule_task_inspect(&service->child, &info);
    if (rc) return rc;
    if (info.state != PACHA_LIVE) return PACHA_CLOSED;
    rc = pacha_sys_fd_close(service->ready);
    if (!rc) service->ready = PACHA_NO_FD;
    return rc;
}

int capsule_service_close(struct capsule_service *service)
{
    if (!service) return PACHA_INVALID;
    if (service->ready >= 0) {
        int rc = pacha_sys_fd_close(service->ready);
        if (rc) return rc;
        service->ready = PACHA_NO_FD;
    }
    return capsule_task_close(&service->child);
}

/* 終了と準備完了は持続条件なので、起動直後に通知済みでも登録時に拾える。
 * 途中で登録に失敗した場合は、呼出側が子を止めて監督FDを閉じる。 */
int capsule_service_watch(int set, const struct capsule_service *service,
                          uint64_t ready_cookie, uint64_t exit_cookie)
{
    if (!service) return PACHA_INVALID;
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD, .flags = PACHA_ONESHOT,
        .fd = service->child.task, .conditions = PACHA_EXITED, .cookie = exit_cookie,
    };
    int rc = pacha_sys_wait_control(set, add);
    if (rc) return rc;
    add.fd = service->ready;
    add.conditions = PACHA_READABLE;
    add.cookie = ready_cookie;
    return pacha_sys_wait_control(set, add);
}

/* 依存先がすべて準備済みのものをまとめて返す。待機と再試行は利用者が決める。 */
uint32_t capsule_runnable(uint32_t pending, uint32_t ready, const uint32_t *dependencies)
{
    uint32_t result = 0;
    while (pending) {
        unsigned i = __builtin_ctz(pending);
        if (!(dependencies[i] & ~ready)) result |= 1u << i;
        pending &= pending - 1;
    }
    return result;
}
