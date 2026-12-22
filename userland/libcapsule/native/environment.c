#include <pacha/capsule.h>

int capsule_create(struct capsule *env, struct capsule_placement parent, struct pacha_budget budget)
{
    if (!env || parent.job < 0 || parent.factory < 0) return PACHA_INVALID;
    if (env->placement.job >= 0 || env->placement.factory >= 0) return PACHA_BUSY;

    struct pacha_derive derive = {
        budget, PACHA_R_INSPECT | PACHA_R_USE | PACHA_R_DELEGATE | PACHA_R_REVOKE | PACHA_R_TRANSFER
    };
    int factory = pacha_sys_factory_derive(parent.factory, derive);
    if (factory < 0) return factory;

    /* 管理用Jobは作成者に課金し、子の予算枯渇から独立させる。 */
    struct pacha_create create = {
        PACHA_NO_FD, 0, PACHA_R_USE | PACHA_R_CONTROL | PACHA_R_WAIT |
                        PACHA_R_INSPECT | PACHA_R_DELEGATE | PACHA_R_TRANSFER
    };
    int job = pacha_sys_job_create(parent.job, create);
    if (job < 0) {
        pacha_sys_fd_close(factory);
        return job;
    }
    env->placement = (struct capsule_placement){job, factory};
    return 0;
}

int capsule_terminate(const struct capsule *env, int reason)
{
    if (!env) return PACHA_INVALID;
    return pacha_sys_job_terminate(env->placement.job, (struct pacha_reason){reason, 0});
}

int capsule_wait(const struct capsule *env, uint64_t deadline)
{
    if (!env) return PACHA_INVALID;
    _Alignas(8) struct pacha_watch watch = {env->placement.job, PACHA_EXITED};
    struct pacha_once wait = {{(uintptr_t)&watch, 1}, deadline};
    int rc;
    do rc = pacha_sys_wait_once(wait); while (rc == PACHA_AGAIN && deadline);
    return rc < 0 ? rc : 0;
}

int capsule_destroy(struct capsule *env)
{
    if (!env) return PACHA_INVALID;
    struct capsule_placement *p = &env->placement;
    if (p->job >= 0) {
        struct pacha_job_info info;
        int rc = pacha_sys_job_query(p->job, &info);
        if (rc) return rc;
        if (info.state != PACHA_JOB_TERMINATED) return PACHA_BUSY;
        rc = pacha_sys_fd_close(p->job);
        if (rc) return rc;
        p->job = PACHA_NO_FD;
    }
    if (p->factory >= 0) {
        int rc = pacha_sys_factory_revoke(p->factory);
        if (rc) return rc;
        rc = pacha_sys_fd_close(p->factory);
        if (rc) return rc;
        p->factory = PACHA_NO_FD;
    }
    return 0;
}
