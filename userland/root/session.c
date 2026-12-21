#include "root.h"
#include "../sessiond/include/boot.h"

/* rootが持つのはsessiondの起動ごとに一組。個々のセッションは把握しない。 */
int pool_prepare(struct pool *pool, struct pacha_budget limit, struct capsule_spec *spec)
{
    struct pacha_derive budget = {
        limit, PACHA_R_DELEGATE | PACHA_R_REVOKE | PACHA_R_TRANSFER
    };
    pool->factory = pacha_sys_factory_derive(PACHA_BOOT_FACTORY, budget);
    if (pool->factory < 0) return pool->factory;

    struct pacha_create job = {PACHA_NO_FD, 0, SESSIONS_JOB_RIGHTS};
    pool->job = pacha_sys_job_create(PACHA_BOOT_JOB, job);
    if (pool->job < 0) return pool->job;

    /* 管理者の実行資源はサービス側で負担し、委譲枠の枯渇時にも回収を続ける。 */
    pool->placement = (struct capsule_placement){pool->job, PACHA_NO_FD};
    spec->placement = &pool->placement;
    int error = capsule_grant(spec, pool->job, SESSIONS_JOB, SESSIONS_JOB_RIGHTS);
    if (error) return error;
    return capsule_grant(spec, pool->factory, SESSIONS_POOL, PACHA_R_DELEGATE);
}

void pool_release(struct pool *pool)
{
    /* 監督役が起動途中でも、旧世代の子が動いたまま次の管理者を起動しない。 */
    if (pool->job >= 0) {
        struct pacha_reason reason = {PACHA_CANCELLED, 0};
        int error = pacha_sys_job_terminate(pool->job, reason);
        if (error) fatal("sessions.terminate", error);
        _Alignas(8) struct pacha_watch watch = {pool->job, PACHA_EXITED};
        struct pacha_once wait = {{(uintptr_t)&watch, 1}, PACHA_FOREVER};
        do error = pacha_sys_wait_once(wait); while (error == PACHA_AGAIN);
        if (error < 0) fatal("sessions.wait", error);
    }
    if (pool->factory >= 0) {
        int error = pacha_sys_factory_revoke(pool->factory);
        if (error) fatal("sessions.revoke", error);
    }
}
