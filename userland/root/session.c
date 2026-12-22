#include "root.h"
#include "../sessiond/include/boot.h"

int pool_prepare(struct pool *pool, struct pacha_budget limit, struct capsule_spec *spec)
{
    struct capsule_placement parent = {PACHA_BOOT_JOB, PACHA_BOOT_FACTORY};
    int rc = capsule_create(&pool->env, parent, limit);
    if (rc) return rc;

    /* 管理者は同じJobに入れ、実行資源は環境の予算枯渇から独立させる。 */
    struct capsule_placement p = pool->env.placement;
    pool->placement = (struct capsule_placement){p.job, PACHA_NO_FD};
    spec->placement = &pool->placement;
    rc = capsule_grant(spec, p.job, SESSIONS_JOB, SESSIONS_JOB_RIGHTS);
    if (rc) return rc;
    return capsule_grant(spec, p.factory, SESSIONS_POOL, PACHA_R_DELEGATE);
}

void pool_release(struct pool *pool)
{
    if (pool->env.placement.job < 0) return;
    int rc = capsule_terminate(&pool->env, PACHA_CANCELLED);
    if (!rc) rc = capsule_wait(&pool->env, PACHA_FOREVER);
    if (!rc) rc = capsule_destroy(&pool->env);
    if (rc) fatal("sessions.release", rc);
}
