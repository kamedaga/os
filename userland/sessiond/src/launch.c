#include "deployment.h"
#include "../../filed/include/filed/credential_memory.h"
#include <pacha/channel.h>

int reserve_files(unsigned extra)
{
    /* 二つの環境、監督用Factory、二組のTask・通知、端点と保留中の返信権。
     * 起動時の一時FDと次の受信に必要な枠も確保しておく。 */
    struct pacha_table_info table;
    int error = pacha_sys_fd_table((struct pacha_value){0}, &table);
    if (error) return error;
    unsigned need = extra + 5 + 4 + 3 + 3 + 1 + PACHA_IPC_FDS;
    if (table.free >= need) return 0;
    struct pacha_value capacity = {(uint64_t)table.capacity + need - table.free};
    return pacha_sys_fd_table(capacity, &table);
}

static int watch_service(int set, struct session *s, struct capsule_service *service,
                         enum notification ready, enum notification exited)
{
    uint64_t key = s->id << COOKIE_BITS;
    return capsule_service_watch(set, service, key | ready, key | exited);
}

/* 起動側だけが接続先のプロトコルを知る。ここでは呼出端を1本公開する。 */
static int start_provider(int set, struct session *s)
{
    const struct provider *p = &s->profile->service;
    struct capsule_spec spec = {
        .name = p->name, .elf = p->image, .size = p->bytes, .self_rights = p->self,
        .placement = &s->workload.placement, .inherit_affinity = 1,
    };
    struct capsule_port port = {
        p->port, p->capacity, PACHA_R_CALL | PACHA_R_TRANSFER, PACHA_R_RECV | PACHA_R_WAIT
    };
    int rc = capsule_grant(&spec, 1, 1, PACHA_R_WRITE);
    if (!rc) rc = capsule_grant(&spec, 2, 2, PACHA_R_WRITE);
    if (!rc) rc = capsule_service_start(&s->provider, &spec, &port, &s->client, 1);
    if (!rc) rc = watch_service(set, s, &s->provider, PROVIDER_READY, PROVIDER_EXIT);
    return rc;
}

int prepare(int set, struct session *s)
{
    int rc = reserve_files(0);
    if (rc) return rc;
    const struct profile *p = s->profile;
    /* 子Factory二つの管理領域を親に残す。監督役はWorkloadの外に置く。 */
    struct pacha_budget total = {
        p->supervisor.bytes + p->workload.bytes + 4096,
        p->supervisor.pages + p->workload.pages,
    };
    rc = capsule_create(&s->env, s->parent, total);
    if (rc) return rc;
    struct pacha_derive budget = {p->supervisor, PACHA_R_USE};
    s->supervisor_factory = pacha_sys_factory_derive(s->env.placement.factory, budget);
    if (s->supervisor_factory < 0) return s->supervisor_factory;
    rc = capsule_create(&s->workload, s->env.placement, p->workload);
    if (rc) return rc;

    /* 子の起動前に回収経路を確保する。 */
    rc = watch(set, s->env.placement.job, PACHA_EXITED, s->id, SESSION_EXIT);
    if (!rc && p->service.image) rc = start_provider(set, s);
    return rc;
}

int launch(int set, struct session *s, int input, int files, int terminal)
{
    const struct profile *p = s->profile;
    struct capsule_placement placement = {s->env.placement.job, s->supervisor_factory};
    struct lprs_start init = p->init;
    if (local_info()) init.gpu = init.input = 0;
    init.terminal = terminal;
    init.control = s->control >= 0;
    init.report_lifecycle = !s->deployment;
    int ptmx = s->deployment ? s->deployment->terminal : PTMX_GRANT;
    init.ptmx = ptmx >= 0 && (s->deployment || init.control);
    init.network = s->network >= 0;
    struct capsule_blob blobs[4] = {
        {LPRS_HEADER, &init, sizeof init},
        {LPRS_IMAGE, p->image, p->init.image_bytes},
    };
    unsigned count = 2;
    if (s->packed) {
        size_t size = ((init.program_size + 7u) & ~7u) + init.loader_size;
        blobs[count++] = (struct capsule_blob){LPRS_PACKED, s->packed, size};
    }
    if (init.inherited_identity) {
        const struct file_credentials *ids = s->deployment->identity;
        blobs[count++] = (struct capsule_blob){LPRS_IDENTITY, ids, credential_bytes(ids->count)};
    }
    struct capsule_spec spec = {
        .name = p->name, .elf = supervisor_image, .size = supervisor_bytes,
        .placement = &placement, .inherit_affinity = 1,
        .self_rights = PACHA_R_SPAWN | PACHA_R_INSPECT,
        .blobs = blobs, .blob_count = count,
    };
    unsigned rights = PACHA_R_READ | PACHA_R_TRANSFER;
    if (init.program[0]) {
        rights = terminal ? PACHA_R_CALL : PACHA_R_READ | PACHA_R_WAIT | PACHA_R_TRANSFER;
    }
    int error = capsule_grant(&spec, input, 0, rights);
    if (!error) {
        int output = s->output >= 0 ? s->output : 1;
        error = capsule_grant(&spec, output, 1, PACHA_R_WRITE | PACHA_R_TRANSFER);
    }
    if (!error) {
        int diagnostic = s->diagnostic >= 0 ? s->diagnostic : 2;
        error = capsule_grant(&spec, diagnostic, 2, PACHA_R_WRITE | PACHA_R_TRANSFER);
    }
    if (!error) {
        error = capsule_grant(&spec, s->workload.placement.job, LPRS_JOB, LPRS_JOB_RIGHTS);
    }
    if (!error) {
        error = capsule_grant(&spec, s->workload.placement.factory, LPRS_FACTORY, PACHA_R_USE);
    }
    if (!error && init.program[0]) {
        error = capsule_grant(&spec, POLICY_GRANT, LPRS_POLICY, PACHA_R_CALL);
    }
    if (!error && init.ptmx) {
        error = capsule_grant(&spec, ptmx, LPRS_PTMX, PACHA_R_CALL);
    }
    if (!error && init.input)
        error = capsule_grant(&spec, INPUT_GRANT, LPRS_INPUT, PACHA_R_CALL | PACHA_R_TRANSFER);
    if (!error && init.gpu)
        error = capsule_grant(&spec, GPU_RENDER_GRANT, LPRS_GPU_RENDER, PACHA_R_CALL | PACHA_R_TRANSFER);
    if (!error && init.gpu == 2)
        error = capsule_grant(&spec, GPU_PRIMARY_GRANT, LPRS_GPU_PRIMARY, PACHA_R_CALL | PACHA_R_TRANSFER);
    if (!error && init.network) {
        error = capsule_grant(&spec, s->network, LPRS_NETWORK, PACHA_R_CALL);
    }
    if (!error && init.control) {
        error = capsule_grant(&spec, s->control, CAP_CONTROL, PACHA_R_SEND);
    }
    if (!error && files >= 0) {
        error = capsule_grant(&spec, files, LPRS_FILES, PACHA_R_CALL | PACHA_R_TRANSFER);
    }
    if (!error) {
        error = capsule_service_start(&s->supervisor, &spec, NULL, NULL, 0);
    }
    if (!error) {
        error = watch_service(set, s, &s->supervisor, READY, SUPERVISOR_EXIT);
    }
    return error;
}

void terminate(struct session *s, int reason)
{
    if (s->deployment) deployment_fail(s, reason);
    /* PREPAREの呼出元には起動失敗と通信断を区別して返す。 */
    if (s->pending_reply >= 0) {
        struct session_response response = {.status = reason < 0 ? reason : PACHA_CLOSED};
        struct pacha_message reply;
        check(ipc_message(&reply, &response, sizeof response), "ipc.message");
        if (pacha_sys_ipc_reply(s->pending_reply, reply))
            check(pacha_sys_fd_close(s->pending_reply), "reply.close");
        s->pending_reply = PACHA_NO_FD;
    }
    check(capsule_terminate(&s->env, reason), "session.terminate");
    s->state = SESSION_STOPPING;
    s->deadline = PACHA_FOREVER;
}

void collect(struct session *s)
{
    /* 起動前の失敗だけは同期して空の枝を閉じる。通常は終了通知後に来る。 */
    if (s->env.placement.job >= 0 && s->state != SESSION_STOPPING) {
        check(capsule_terminate(&s->env, PACHA_CANCELLED), "rollback.terminate");
        check(capsule_wait(&s->env, PACHA_FOREVER), "rollback.wait");
    }
    deployment_close(s);
    check(capsule_service_close(&s->supervisor), "supervisor.close");
    check(capsule_service_close(&s->provider), "provider.close");
    if (s->shared_budget) {
        s->supervisor_factory = PACHA_NO_FD;
        s->workload.placement.factory = PACHA_NO_FD;
    }
    int files[] = {s->pending_reply, s->client, s->supervisor_factory};
    for (unsigned i = 0; i < sizeof files / sizeof *files; ++i)
        if (files[i] >= 0) check(pacha_sys_fd_close(files[i]), "session.close");
    check(capsule_destroy(&s->workload), "workload.destroy");
    check(capsule_destroy(&s->env), "session.destroy");
}
