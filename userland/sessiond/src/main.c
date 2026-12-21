#include "manager.h"
#include <pacha/channel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct session *sessions;
static uint64_t last_id;
static int events;

void check(int status, const char *operation)
{
    if (status >= 0) return;
    /* 管理状態を保証できない場合はrootによる外側のJobの回収に委ねる。 */
    fprintf(stderr, "sessiond: %s failed (%d)\n", operation, status);
    exit(1);
}

uint64_t now(void)
{
    struct pacha_time time;
    check(pacha_sys_time_read((struct pacha_value){PACHA_MONOTONIC}, &time), "time.read");
    return time.ns;
}

int watch(int set, int fd, unsigned condition, uint64_t id, enum notification event)
{
    /* 同一バッチに解放前の通知が残っても、再利用されたFDやアドレスに届かない。 */
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD, .fd = fd, .conditions = condition,
        .flags = event == CONTROL ? 0 : PACHA_ONESHOT, .cookie = (id << 2) | event,
    };
    return pacha_sys_wait_control(set, add);
}

static struct session **find(uint64_t id)
{
    struct session **link = &sessions;
    while (*link && (*link)->id != id) link = &(*link)->next;
    return link;
}

static int create(const struct profile *p, struct session **out)
{
    if (last_id == UINT64_MAX >> 2) return PACHA_LIMIT;
    struct session *s = malloc(sizeof *s);
    if (!s) return PACHA_NO_MEMORY;
    *s = (struct session){
        .profile = p, .id = ++last_id, .state = SESSION_STARTING,
        .child = CAPSULE_INIT, .ready = PACHA_NO_FD,
        .factory = PACHA_NO_FD, .supervisor = PACHA_NO_FD, .workload = PACHA_NO_FD,
        .job = PACHA_NO_FD, .members = PACHA_NO_FD,
    };
    int error = launch(events, s);
    if (error && s->child.task < 0) {
        collect(s);
        free(s);
        return error;
    }
    s->next = sessions;
    sessions = s;
    if (error) {
        terminate(s, error);
        return error;
    }
    s->deadline = now() + p->timeout_ns;
    *out = s;
    fprintf(stderr, "sessiond: %s session %llu starting\n", p->name, (unsigned long long)s->id);
    return 0;
}

static int dispatch(const struct session_request *request, struct session **out)
{
    if (request->reserved) return PACHA_INVALID;
    if (request->operation == SESSION_CREATE) {
        if (request->id || !memchr(request->profile, 0, sizeof request->profile))
            return PACHA_INVALID;
        for (unsigned i = 0; i < profile_count; ++i)
            if (!strcmp(request->profile, profiles[i].name)) return create(&profiles[i], out);
        return PACHA_INVALID;
    }
    if (!request->id || request->profile[0] ||
        (request->operation != SESSION_QUERY && request->operation != SESSION_STOP))
        return PACHA_INVALID;
    struct session *s = *find(request->id);
    if (!s) return PACHA_CLOSED;
    if (request->operation == SESSION_STOP && s->state != SESSION_STOPPING) {
        /* 監督役に終了結果の整理を任せる。停止の再送では猶予を延長しない。 */
        struct pacha_reason reason = {PACHA_CANCELLED, 0};
        int error = pacha_sys_job_terminate(s->members, reason);
        if (error) return error;
        s->state = SESSION_STOPPING;
        s->deadline = now() + s->profile->stop_ns;
    }
    *out = s;
    return 0;
}

static void serve(void)
{
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, 0};
    int error = ipc_receive(SESSIONS_CONTROL, limit, &box);
    if (error == PACHA_AGAIN) return;
    check(error, "ipc.receive");

    struct session *s = NULL;
    struct session_request request = {0};
    struct session_response response = {.status = PACHA_INVALID};
    const struct pacha_message *message = &box.delivery.message;
    if (box.delivery.reply >= 0 && !message->count && message->size == sizeof request) {
        memcpy(&request, message->data, sizeof request);
        response.status = dispatch(&request, &s);
        if (s) {
            response.id = s->id;
            response.state = s->state;
        }
    }
    struct pacha_message reply;
    check(ipc_message(&reply, &response, sizeof response), "ipc.message");
    error = ipc_reply(&box, &reply);
    ipc_release(&box);
    /* 作成結果を受け取れなかった依頼者には停止に使うIDがない。 */
    if (error && s && request.operation == SESSION_CREATE) terminate(s, PACHA_CANCELLED);
}

static void notify(uint64_t cookie)
{
    if (cookie == CONTROL) {
        serve();
        return;
    }
    struct session **link = find(cookie >> 2);
    struct session *s = *link;
    if (!s) return;
    if ((cookie & 3) == SESSION_EXIT) {
        *link = s->next;
        collect(s);
        fprintf(stderr, "sessiond: %s session %llu terminated\n",
                s->profile->name, (unsigned long long)s->id);
        free(s);
        return;
    }
    if (s->state == SESSION_STOPPING && (cookie & 3) != SUPERVISOR_EXIT) return;

    /* READYと終了が同時に届いたときは、既に終了した監督役を公開しない。 */
    struct pacha_task_info info;
    check(capsule_inspect(&s->child, &info), "supervisor.inspect");
    if (info.state == PACHA_FINISHED) {
        terminate(s, info.result);
        return;
    }
    if (s->state != SESSION_STARTING || info.state != PACHA_LIVE || (cookie & 3) != READY) return;
    uint64_t value;
    struct pacha_range data = {(uintptr_t)&value, sizeof value};
    int n = pacha_sys_io_read(s->ready, (struct pacha_list){(uintptr_t)&data, 1});
    if (n != sizeof value || value != 1) {
        terminate(s, PACHA_INVALID);
        return;
    }
    check(pacha_sys_fd_close(s->ready), "ready.close");
    s->ready = PACHA_NO_FD;
    s->state = SESSION_RUNNING;
    s->deadline = PACHA_FOREVER;
}

static uint64_t expire(void)
{
    uint64_t deadline = PACHA_FOREVER, time = now();
    for (struct session *s = sessions; s; s = s->next) {
        if (s->deadline <= time) {
            const char *phase = s->state == SESSION_STARTING ? "ready" : "stop";
            fprintf(stderr, "sessiond: %s %s timeout\n", s->profile->name, phase);
            terminate(s, PACHA_TIMEOUT);
        }
        if (s->deadline < deadline) deadline = s->deadline;
    }
    return deadline;
}

int main(void)
{
    events = pacha_sys_wait_bind((struct pacha_create){
        PACHA_NO_FD, 0, PACHA_R_CONTROL | PACHA_R_WAIT
    });
    check(events, "wait.bind");
    check(watch(events, SESSIONS_CONTROL, PACHA_READABLE, 0, CONTROL), "control.watch");
    check(capsule_ready(), "ready");
    for (;;) {
        struct pacha_event batch[PACHA_BATCH];
        struct pacha_value deadline = {expire()};
        int n = pacha_sys_wait_next(events, deadline, batch, PACHA_BATCH);
        if (n == PACHA_TIMEOUT || n == PACHA_AGAIN) continue;
        check(n, "wait.next");
        for (int i = 0; i < n; ++i) notify(batch[i].cookie);
    }
}
