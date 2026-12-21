#include "../include/lpr_supervisor/session.h"
#include <pacha/capsule.h>
#include <pachaos/start.h>
#include <stdbool.h>
#include <stdio.h>

enum notification { INIT_READY = 1, INIT_EXIT, WORKLOAD_EXIT };

struct supervisor {
    struct capsule init;
    int events, ready;
    const char *name;
};

static int watch(int set, int fd, unsigned condition, enum notification key)
{
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD, .fd = fd, .conditions = condition,
        .flags = PACHA_ONESHOT, .cookie = key,
    };
    return pacha_sys_wait_control(set, add);
}

static int start_init(struct supervisor *s)
{
    struct pacha_job_info job;
    int error = pacha_sys_job_query(LPRS_JOB, &job);
    if (error) return error;
    if (job.state != PACHA_JOB_ACTIVE || job.tasks || job.children) return PACHA_BUSY;

    s->events = pacha_sys_wait_bind((struct pacha_create){
        PACHA_NO_FD, 0, PACHA_R_CONTROL | PACHA_R_WAIT
    });
    if (s->events < 0) return s->events;
    error = watch(s->events, LPRS_JOB, PACHA_EXITED, WORKLOAD_EXIT);
    if (error) return error;

    struct pacha_alloc event = {
        .create = {PACHA_NO_FD, 0, PACHA_R_TRANSFER | PACHA_R_READ | PACHA_R_WAIT | PACHA_R_WRITE}
    };
    s->ready = pacha_sys_io_event(event);
    if (s->ready < 0) return s->ready;
    error = watch(s->events, s->ready, PACHA_READABLE, INIT_READY);
    if (error) return error;

    /* 初期イメージはsessiondが読取り専用で渡す。子には管理FDを渡さず、所属と
     * 既定Factoryを生成時に設定する。以降のcloneも同じ枝へ入る。 */
    const struct lprs_start *header = (const void *)LPRS_HEADER;
    struct capsule_placement placement = {LPRS_JOB, LPRS_FACTORY};
    struct capsule_spec spec = {
        .name = "init", .elf = (const void *)LPRS_IMAGE, .size = header->image_bytes,
        .inherit_affinity = 1, .placement = &placement,
        .self_rights = PACHA_R_SPAWN | PACHA_R_EXEC | PACHA_R_INSPECT | PACHA_R_SIGNAL,
    };
    for (unsigned fd = 0; fd < 3 && !error; ++fd)
        error = capsule_grant(&spec, fd, fd, fd ? PACHA_R_WRITE : PACHA_R_READ);
    if (!error) error = capsule_grant(&spec, s->ready, PACHA_READY_FD, PACHA_R_WRITE);
    if (!error) error = capsule_spawn(&spec, &s->init);
    if (error) return error;

    /* EXITEDは持続条件。監視の登録前に終了していても取りこぼさない。 */
    error = watch(s->events, s->init.task, PACHA_EXITED, INIT_EXIT);
    if (error) return error;
    struct pacha_range image = {LPRS_IMAGE, (spec.size + 4095) & ~UINT64_C(4095)};
    error = pacha_sys_memory_unmap(PACHA_LIBC_SELF, image);
    if (error) return error;
    return pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){LPRS_HEADER, 4096});
}

static int announce(struct supervisor *s)
{
    uint64_t value = 0;
    struct pacha_range data = {(uintptr_t)&value, sizeof value};
    int n = pacha_sys_io_read(s->ready, (struct pacha_list){(uintptr_t)&data, 1});
    if (n != sizeof value || value != 1) return PACHA_INVALID;
    int error = pacha_sys_fd_close(s->ready);
    if (error) return error;
    s->ready = PACHA_NO_FD;
    fprintf(stderr, "lpr_supervisor: %s PID 1 ready\n", s->name);
    return capsule_ready();
}

static int monitor(struct supervisor *s, int *result)
{
    bool draining = false;
    for (;;) {
        struct pacha_event events[3];
        int n = pacha_sys_wait_next(s->events, (struct pacha_value){PACHA_FOREVER}, events, 3);
        if (n == PACHA_AGAIN) continue;
        if (n < 0) return n;
        bool ready = false, exited = false;
        for (int i = 0; i < n; ++i) {
            ready |= events[i].cookie == INIT_READY;
            exited |= events[i].cookie == WORKLOAD_EXIT;
        }
        if (draining) {
            if (exited) return 0;
            continue;
        }

        /* 通知の順序によらず、終了が確定したPID 1を準備済みにしない。 */
        struct pacha_task_info info;
        int error = capsule_inspect(&s->init, &info);
        if (error) return error;
        if (info.state == PACHA_FINISHED) {
            *result = info.result;
            if (exited) return 0;
            /* PID表への登録前に親が消えた子も回収する。最後の子の退避まで
             * 監督役は生きたまま、起動前から購読していたJobの完了を待つ。 */
            struct pacha_reason reason = {info.result, 0};
            error = pacha_sys_job_terminate(LPRS_JOB, reason);
            if (error) return error;
            draining = true;
        } else if (ready && info.state == PACHA_LIVE) {
            error = announce(s);
            if (error) return error;
        }
    }
}

int main(int argc, char **argv)
{
    if (argc != 1) return 1;
    struct supervisor s = {
        .init = CAPSULE_INIT, .events = PACHA_NO_FD, .ready = PACHA_NO_FD, .name = argv[0],
    };
    int result = 0;
    int error = start_init(&s);
    if (!error) error = monitor(&s, &result);
    /* 監視自体の構築に失敗した場合は、外側のrootがSession全体の終了を待つ。 */
    if (error) pacha_sys_job_terminate(LPRS_JOB, (struct pacha_reason){error, 0});
    if (s.events >= 0) pacha_sys_fd_close(s.events);
    if (s.ready >= 0) pacha_sys_fd_close(s.ready);
    capsule_close(&s.init);
    if (error) {
        fprintf(stderr, "lpr_supervisor: %s failed (%d)\n", s.name, error);
        return 1;
    }
    fprintf(stderr, "lpr_supervisor: %s workload exited (%d)\n", s.name, result);
    return result;
}
