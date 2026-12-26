#include "root.h"
#include <stdio.h>

static void failure(unsigned id, const char *reason, int status)
{
    const struct definition *d = &services[id];
    struct instance *s = &instances[id];
    uint64_t time = now();
    fprintf(stderr, "root: %s %s (%d)\n", d->name, reason, status);
    if (!s->retries || time - s->window_start >= d->window_ms * MS) {
        s->window_start = time;
        s->retries = 0;
    }
    if (s->retries >= d->attempts) {
        s->state = DISABLED;
        fprintf(stderr, "root: %s disabled\n", d->name);
        return;
    }
    ++s->retries;
    s->state = PENDING;
    s->deadline = time + d->delay_ms * MS;
    fprintf(stderr, "root: %s retry %u/%u\n", d->name, s->retries, d->attempts);
}

static void stop(unsigned id, bool timeout)
{
    struct instance *s = &instances[id];
    if (s->state != READY && s->state != STARTING) return;
    fprintf(stderr, "root: %s stopping\n", services[id].name);
    s->state = STOPPING;
    s->retry_after_stop = timeout;
    /* 最後の利用端を閉じて、所有者による書戻しや装置の停止を待つ。 */
    if ((services[id].storage || services[id].device_fd) && !timeout && s->service.ready < 0) {
        for (unsigned i = 0; i < services[id].port_count; ++i) {
            int rc = pacha_sys_fd_close(s->clients[i]);
            if (rc) fatal("service.close", rc);
            s->clients[i] = PACHA_NO_FD;
        }
        return;
    }
    int error = capsule_task_terminate(&s->service.child, timeout ? PACHA_TIMEOUT : PACHA_CANCELLED);
    if (error) {
        struct pacha_task_info info;
        if (capsule_task_inspect(&s->service.child, &info) || info.state < PACHA_EXITING)
            fatal("task.terminate", error);
    }
}

/* 表は依存順なので1回の前向き走査で間接利用者まで求められる。
 * 順序だけを指定したafterは停止の伝播に含めない。 */
static void stop_users(unsigned id)
{
    unsigned affected = 1u << id;
    for (unsigned i = id + 1; i < service_count; ++i)
        if (services[i].connected & affected) affected |= 1u << i;
    for (unsigned i = service_count; i-- > id + 1;)
        if (affected & (1u << i)) stop(i, false);
}

static void reap(void)
{
    for (unsigned i = 0; i < service_count; ++i) {
        struct instance *s = &instances[i];
        if (s->service.child.task < 0) continue;
        struct pacha_task_info info;
        int error = capsule_task_inspect(&s->service.child, &info);
        if (error) fatal("task.inspect", error);
        if (info.state != PACHA_FINISHED) continue;
        if (s->state != STOPPING) {
            stop_users(i);
            release(i);
            failure(i, "exited", info.result);
        } else {
            release(i);
            if (s->retry_after_stop) failure(i, "ready timeout", PACHA_TIMEOUT);
            else {
                s->state = PENDING;
                s->deadline = 0;
            }
        }
    }
}

static void check_ready(unsigned id)
{
    struct instance *s = &instances[id];
    int rc = capsule_service_ready(&s->service);
    if (rc == PACHA_AGAIN) {
        if (now() >= s->deadline) stop(id, true);
        return;
    }
    if (rc == PACHA_CLOSED) return;
    if (rc) {
        fprintf(stderr, "root: %s invalid ready event\n", services[id].name);
        stop(id, true);
        return;
    }
    s->state = READY;
    fprintf(stderr, "root: %s ready\n", services[id].name);
}

static int events;

static bool start_one(unsigned cpus, uint64_t *deadline)
{
    unsigned ready = 0, pending = 0;
    uint32_t dependencies[MAX_SERVICES];
    for (unsigned i = 0; i < service_count; ++i) {
        dependencies[i] = services[i].connected | services[i].after;
        if (instances[i].state == READY) ready |= 1u << i;
        if (instances[i].state == PENDING) pending |= 1u << i;
        /* 古い接続が残っている間は再起動を保留する。 */
        if (instances[i].state == STOPPING) return false;
    }
    unsigned runnable = capsule_runnable(pending, ready, dependencies);
    while (runnable) {
        unsigned i = __builtin_ctz(runnable);
        runnable &= runnable - 1;
        const struct definition *d = &services[i];
        struct instance *s = &instances[i];
        if (s->deadline > now()) {
            if (s->deadline < *deadline) *deadline = s->deadline;
            continue;
        }
        int error = launch(i, cpus);
        if (error) failure(i, "launch error", error);
        else {
            error = capsule_service_watch(events, &s->service, i * 2, i * 2 + 1);
            if (error) fatal("service.watch", error);
            s->state = STARTING;
            s->deadline = now() + d->timeout_ms * MS;
            fprintf(stderr, "root: %s starting\n", d->name);
        }
        return true;
    }
    return false;
}

static bool wait_changes(uint64_t deadline)
{
    bool active = false;
    for (unsigned i = 0; i < service_count; ++i) {
        struct instance *s = &instances[i];
        if (s->service.child.task >= 0) active = true;
        if (s->state == STARTING && s->deadline < deadline) deadline = s->deadline;
    }
    if (!active && deadline == PACHA_FOREVER) return false;
    struct pacha_event batch[PACHA_BATCH];
    int result = pacha_sys_wait_next(events, (struct pacha_value){deadline}, batch, PACHA_BATCH);
    if (result < 0 && result != PACHA_TIMEOUT && result != PACHA_AGAIN)
        fatal("wait", result);
    return true;
}

void supervise(unsigned cpus)
{
    events = pacha_sys_wait_bind((struct pacha_create){-1, 0, PACHA_R_CONTROL | PACHA_R_WAIT});
    if (events < 0) fatal("service.bind", events);
    uint64_t end = shutdown_ms ? now() + shutdown_ms * MS : PACHA_FOREVER;
    bool shutting_down = false, announced = false;
    for (;;) {
        reap();
        if (!shutting_down && (now() >= end || (announced && stop_when_ready))) {
            shutting_down = true;
            for (unsigned i = service_count; i-- > 0;) stop(i, false);
        }
        uint64_t deadline = shutting_down ? PACHA_FOREVER : end;
        if (!shutting_down) {
            unsigned ready = 0;
            for (unsigned i = 0; i < service_count; ++i) {
                if (instances[i].state == STARTING) check_ready(i);
                if (instances[i].state == READY) ++ready;
            }
            if (start_one(cpus, &deadline)) continue;
            if (!announced && ready == service_count) {
                int error = capsule_ready();
                if (error) fatal("ready.write", error);
                announced = true;
                if (stop_when_ready) continue;
            }
        }
        if (!wait_changes(deadline)) {
            if (!shutting_down) fatal("no runnable services", PACHA_CLOSED);
            if (!announced) {
                int error = pacha_sys_fd_close(PACHA_READY_FD);
                if (error) fatal("ready.close", error);
            }
            pacha_sys_fd_close(events);
            return;
        }
    }
}
