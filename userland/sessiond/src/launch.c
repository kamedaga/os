#include "manager.h"

static int split_budget(struct session *s)
{
    const struct profile *p = s->profile;
    /* 二つの子Factoryの管理領域は親に残し、相互に予算を貸し出さない。 */
    struct pacha_budget total = {
        p->supervisor.bytes + p->workload.bytes + 4096,
        p->supervisor.pages + p->workload.pages,
    };
    struct pacha_derive parent = {total, PACHA_R_DELEGATE | PACHA_R_REVOKE};
    s->factory = pacha_sys_factory_derive(SESSIONS_POOL, parent);
    if (s->factory < 0) return s->factory;

    struct pacha_derive supervisor = {p->supervisor, PACHA_R_USE};
    struct pacha_derive workload = {p->workload, PACHA_R_USE | PACHA_R_TRANSFER};
    s->supervisor = pacha_sys_factory_derive(s->factory, supervisor);
    if (s->supervisor < 0) return s->supervisor;
    s->workload = pacha_sys_factory_derive(s->factory, workload);
    return s->workload < 0 ? s->workload : 0;
}

static int spawn(struct session *s)
{
    const struct profile *p = s->profile;
    struct capsule_placement placement = {s->job, s->supervisor};
    struct capsule_blob blobs[] = {
        {LPRS_HEADER, &p->init, sizeof p->init},
        {LPRS_IMAGE, p->image, p->init.image_bytes},
    };
    struct capsule_spec spec = {
        .name = p->name, .elf = supervisor_image, .size = supervisor_bytes,
        .placement = &placement, .inherit_affinity = 1,
        .self_rights = PACHA_R_SPAWN | PACHA_R_INSPECT,
        .blobs = blobs, .blob_count = 2,
    };
    for (int fd = 0; fd < 3; ++fd) {
        uint64_t rights = fd ? PACHA_R_WRITE : PACHA_R_READ;
        int error = capsule_grant(&spec, fd, fd, rights | PACHA_R_TRANSFER);
        if (error) return error;
    }
    int error = capsule_grant(&spec, s->ready, PACHA_READY_FD, PACHA_R_WRITE);
    if (!error) error = capsule_grant(&spec, s->members, LPRS_JOB, LPRS_JOB_RIGHTS);
    if (!error) error = capsule_grant(&spec, s->workload, LPRS_FACTORY, PACHA_R_USE);
    if (error) return error;
    return capsule_spawn(&spec, &s->child);
}

static int reserve_files(void)
{
    /* 常駐する7本とELF転送用の一時FDに加え、次回の受信時に返信権と
     * 不正な添付FDを受け取って破棄するための余裕も残す。 */
    struct pacha_table_info table;
    int error = pacha_sys_fd_table((struct pacha_value){0}, &table);
    if (error) return error;
    unsigned need = 8 + 1 + PACHA_IPC_FDS;
    if (table.free >= need) return 0;
    struct pacha_value capacity = {(uint64_t)table.capacity + need - table.free};
    return pacha_sys_fd_table(capacity, &table);
}

int launch(int set, struct session *s)
{
    int error = reserve_files();
    if (!error) error = split_budget(s);
    if (error) return error;

    struct pacha_create job = {PACHA_NO_FD, 0, SESSIONS_JOB_RIGHTS};
    s->job = pacha_sys_job_create(SESSIONS_JOB, job);
    if (s->job < 0) return s->job;
    job.rights = LPRS_JOB_RIGHTS | PACHA_R_TRANSFER;
    s->members = pacha_sys_job_create(s->job, job);
    if (s->members < 0) return s->members;

    struct pacha_alloc event = {
        .create = {PACHA_NO_FD, 0, PACHA_R_TRANSFER | PACHA_R_READ | PACHA_R_WAIT | PACHA_R_WRITE}
    };
    s->ready = pacha_sys_io_event(event);
    if (s->ready < 0) return s->ready;
    /* 実行開始後の失敗でも終了監視だけは必ず残す。 */
    error = watch(set, s->job, PACHA_EXITED, s->id, SESSION_EXIT);
    if (!error) error = watch(set, s->ready, PACHA_READABLE, s->id, READY);
    if (!error) error = spawn(s);
    if (error) return error;
    return watch(set, s->child.task, PACHA_EXITED, s->id, SUPERVISOR_EXIT);
}

void terminate(struct session *s, int reason)
{
    /* 停止の完了は購読で受け取る。他のセッションの要求処理を止めない。 */
    struct pacha_reason cause = {reason, 0};
    check(pacha_sys_job_terminate(s->job, cause), "session.terminate");
    s->state = SESSION_STOPPING;
    s->deadline = PACHA_FOREVER;
}

void collect(struct session *s)
{
    /* 未起動の失敗経路、またはSession Jobの終了確認後にだけ呼ぶ。 */
    if (s->factory >= 0) check(pacha_sys_factory_revoke(s->factory), "factory.revoke");
    check(capsule_close(&s->child), "supervisor.close");
    int files[] = {s->ready, s->members, s->job, s->workload, s->supervisor, s->factory};
    for (unsigned i = 0; i < sizeof files / sizeof *files; ++i)
        if (files[i] >= 0) check(pacha_sys_fd_close(files[i]), "session.close");
}
