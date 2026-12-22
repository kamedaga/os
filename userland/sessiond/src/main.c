#include "local.h"
#include <pacha/channel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct session *sessions;
static uint64_t last_id;
int events;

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
        .flags = (event == CONTROL || event == QUERY) ? 0 : PACHA_ONESHOT, .cookie = (id << COOKIE_BITS) | event,
    };
    return pacha_sys_wait_control(set, add);
}

static struct session **find(uint64_t id)
{
    struct session **link = &sessions;
    while (*link && (*link)->id != id) link = &(*link)->next;
    return link;
}

struct session *new_session(const struct profile *p)
{
    if (last_id == UINT64_MAX >> COOKIE_BITS) return NULL;
    struct session *s = malloc(sizeof *s);
    if (!s) return NULL;
    *s = (struct session){
        .parent = {SESSIONS_JOB, SESSIONS_POOL}, .control = -1,
        .profile = p, .id = ++last_id,
        .state = p->service.image ? SESSION_PREPARING : SESSION_STARTING,
        .env = CAPSULE_INIT, .workload = CAPSULE_INIT,
        .supervisor = CAPSULE_SERVICE_INIT, .provider = CAPSULE_SERVICE_INIT,
        .supervisor_factory = PACHA_NO_FD, .pending_reply = PACHA_NO_FD, .client = PACHA_NO_FD,
    };
    return s;
}

static int create(const struct profile *p, struct session **out, int input, int files, int terminal, int control)
{
    struct session *s = new_session(p);
    if (!s) return PACHA_NO_MEMORY;
    s->control = control;
    int error = prepare(events, s);
    if (!error && !p->service.image) error = launch(events, s, input, files, terminal);
    s->control = -1;
    if (error && s->supervisor.child.task < 0 && s->provider.child.task < 0) {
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

static int start(const struct session_request *req, const struct pacha_message *msg,
                 const struct profile *p, struct session **out)
{
    if (msg->count != (p->init.program[0] ? 2u : 0u)) return PACHA_INVALID;
    unsigned input = req->terminal ? PACHA_R_CALL : PACHA_R_READ | PACHA_R_WAIT;
    if (msg->count && (msg->rights[0] != (input | PACHA_R_TRANSFER) ||
                       msg->rights[1] != (PACHA_R_CALL | PACHA_R_TRANSFER))) return PACHA_DENIED;
    int in = msg->count ? msg->fd[0] : 0;
    int files = msg->count ? (int)msg->fd[1] : PACHA_NO_FD;
    if (req->operation == SESSION_CREATE) return create(p, out, in, files, req->terminal, -1);

    struct session *s = *out;
    if (s->state != SESSION_PREPARED) return PACHA_BUSY;
    int rc = launch(events, s, in, files, req->terminal);
    if (rc) {
        terminate(s, rc);
        return rc;
    }
    s->state = SESSION_STARTING;
    s->deadline = now() + p->timeout_ns;
    return 0;
}

static int dispatch(const struct session_request *req, struct session **out,
                    const struct pacha_message *msg)
{
    if (req->operation == SESSION_DESKTOP) {
        if (local_info() || msg->count != 2 || msg->rights[0] != (PACHA_R_CALL | PACHA_R_TRANSFER) ||
            msg->rights[1] != CAP_SEND_GRANT ||
            !profiles[0].desktop) return PACHA_DENIED;
        return create(&profiles[desktop_entry], out, msg->fd[0], FILES_GRANT, 1, msg->fd[1]);
    }
    if (req->operation == SESSION_ENTER) {
        struct session *s = *find(req->id);
        if (!s || !s->deployment || !msg->count || msg->count > 2) return PACHA_DENIED;
        if (msg->rights[msg->count - 1] != CAP_SEND_GRANT) return PACHA_DENIED;
        if (msg->count == 2 && msg->rights[0] != (PACHA_R_CALL | PACHA_R_TRANSFER)) {
            return PACHA_DENIED;
        }
        *out = s;
        s->control = msg->fd[msg->count - 1];
        int rc = deployment_enter(s, msg->count == 2 ? (int)msg->fd[0] : -1);
        s->control = -1;
        return rc;
    }
    if (msg->count && req->operation != SESSION_CREATE && req->operation != SESSION_START)
        return PACHA_INVALID;
    if (req->terminal > 1 || (req->terminal && !msg->count)) return PACHA_INVALID;
    if (req->operation == SESSION_CREATE || req->operation == SESSION_PREPARE) {
        if (req->id || !memchr(req->profile, 0, sizeof req->profile)) return PACHA_INVALID;
        for (unsigned i = 0; i < profile_count; ++i) {
            const struct profile *p = &profiles[i];
            if (strcmp(req->profile, p->name)) continue;
            /* Desktop 専用の初期プログラムは、名前指定で起動させない。 */
            if (desktop_entry && i == desktop_entry) return PACHA_DENIED;
            if (!!p->service.image != (req->operation == SESSION_PREPARE)) return PACHA_INVALID;
            if (p->service.image) return create(p, out, 0, PACHA_NO_FD, 0, -1);
            return start(req, msg, p, out);
        }
        return PACHA_INVALID;
    }
    if (!req->id || req->profile[0] || (req->operation != SESSION_QUERY &&
        req->operation != SESSION_STOP && req->operation != SESSION_START)) return PACHA_INVALID;
    struct session *s = *find(req->id);
    if (!s) return PACHA_CLOSED;
    *out = s;
    if (req->operation == SESSION_START) return start(req, msg, s->profile, out);
    if (req->operation == SESSION_STOP && s->state != SESSION_STOPPING) {
        if (s->supervisor.child.task < 0) {
            terminate(s, PACHA_CANCELLED);
            return 0;
        }
        int rc = capsule_terminate(&s->workload, PACHA_CANCELLED);
        if (rc) return rc;
        s->state = SESSION_STOPPING;
        s->deadline = now() + s->profile->stop_ns;
    }
    return 0;
}

static void serve(int query)
{
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, 0};
    int error = ipc_receive(query ? QUERY_PORT : SESSIONS_CONTROL, limit, &box);
    if (error == PACHA_AGAIN) return;
    check(error, "ipc.receive");

    struct session *s = NULL;
    struct session_request request = {0};
    struct session_response response = {.status = PACHA_INVALID};
    const struct pacha_message *message = &box.delivery.message;
    if (box.delivery.reply >= 0 && message->size == sizeof(struct cap_command)) {
        deployment_request(&box, query);
        ipc_release(&box);
        return;
    }
    if (!query && box.delivery.reply >= 0 && message->count <= 2 && message->size == sizeof request) {
        memcpy(&request, message->data, sizeof request);
        response.status = dispatch(&request, &s, message);
        if (s) {
            response.id = s->id;
            response.state = s->state;
        }
    }
    /* サービス初期化中も他の環境を操作できるよう、返信権だけを移す。 */
    if (!response.status && request.operation == SESSION_PREPARE) {
        s->pending_reply = box.delivery.reply;
        box.delivery.reply = PACHA_NO_FD;
        ipc_release(&box);
        return;
    }
    struct pacha_message reply;
    check(ipc_message(&reply, &response, sizeof response), "ipc.message");
    error = ipc_reply(&box, &reply);
    ipc_release(&box);
    if (error && !response.status &&
        (request.operation == SESSION_CREATE || request.operation == SESSION_START ||
         request.operation == SESSION_ENTER || request.operation == SESSION_DESKTOP))
        terminate(s, PACHA_CANCELLED);
}

static void publish(struct session *s)
{
    struct session_response response = {.id = s->id, .state = SESSION_PREPARED};
    struct pacha_message reply;
    check(ipc_message(&reply, &response, sizeof response), "ipc.message");
    check(ipc_attach(&reply, s->client, PACHA_R_CALL), "ipc.attach");
    int rc = pacha_sys_ipc_reply(s->pending_reply, reply);
    if (rc) {
        check(pacha_sys_fd_close(s->pending_reply), "reply.close");
        s->pending_reply = PACHA_NO_FD;
        terminate(s, rc);
        return;
    }
    s->pending_reply = PACHA_NO_FD;
    check(pacha_sys_fd_close(s->client), "client.close");
    s->client = PACHA_NO_FD;
    s->state = SESSION_PREPARED;
    s->deadline = now() + s->profile->timeout_ns;
    fprintf(stderr, "sessiond: %s ready in session %llu\n",
            s->profile->service.name, (unsigned long long)s->id);
}

static void notify(uint64_t cookie)
{
    if (cookie == CONTROL || cookie == QUERY) {
        serve(cookie == QUERY);
        return;
    }
    struct session **link = find(cookie >> COOKIE_BITS);
    struct session *s = *link;
    if (!s) return;
    enum notification event = cookie & COOKIE_MASK;
    if (event >= LOCAL_READY) {
        deployment_event(s, event);
        return;
    }
    if (event == SESSION_EXIT) {
        *link = s->next;
        fprintf(stderr, "sessiond: %s session %llu terminated\n",
                s->profile->name, (unsigned long long)s->id);
        s->state = SESSION_STOPPING;
        collect(s);
        free(s);
        return;
    }
    if (event == SUPERVISOR_EXIT || event == PROVIDER_EXIT) {
        /* PID 1の終了でWorkload全体が止まる場合は監督役の後処理を待つ。 */
        if (event == PROVIDER_EXIT && s->supervisor.child.task >= 0) {
            struct pacha_job_info job;
            check(pacha_sys_job_query(s->workload.placement.job, &job), "workload.inspect");
            if (job.state != PACHA_JOB_ACTIVE) return;
        }
        struct capsule_service *service = event == PROVIDER_EXIT ? &s->provider : &s->supervisor;
        struct pacha_task_info info;
        check(capsule_task_inspect(&service->child, &info), "service.inspect");
        terminate(s, info.result);
        return;
    }
    if (event == PROVIDER_READY && s->state == SESSION_PREPARING) {
        int rc = capsule_service_ready(&s->provider);
        if (rc) terminate(s, rc);
        else publish(s);
    } else if (event == READY && s->state == SESSION_STARTING) {
        int rc = capsule_service_ready(&s->supervisor);
        if (rc) terminate(s, rc);
        else {
            s->state = SESSION_RUNNING;
            s->deadline = PACHA_FOREVER;
        }
    }
}

static uint64_t expire(void)
{
    uint64_t deadline = PACHA_FOREVER, time = now();
    for (struct session *s = sessions; s; s = s->next) {
        if (s->deadline <= time) {
            const char *phase = s->state == SESSION_STOPPING ? "stop" : "ready";
            fprintf(stderr, "sessiond: %s %s timeout\n", s->profile->name, phase);
            terminate(s, PACHA_TIMEOUT);
        }
        if (s->deadline < deadline) deadline = s->deadline;
    }
    return deadline;
}

int main(void)
{
    check(local_prepare(), "local.image");
    events = pacha_sys_wait_bind((struct pacha_create){
        PACHA_NO_FD, 0, PACHA_R_CONTROL | PACHA_R_WAIT
    });
    check(events, "wait.bind");
    check(watch(events, SESSIONS_CONTROL, PACHA_READABLE | PACHA_PEER_CLOSED, 0, CONTROL), "control.watch");
    if (local_info()) check(watch(events, QUERY_PORT, PACHA_READABLE, 0, QUERY), "query.watch");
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
