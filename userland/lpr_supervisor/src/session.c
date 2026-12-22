#include "../include/lpr_supervisor/session.h"
#include <pacha/capsule.h>
#include "../../sessiond/include/plan.h"
#include <pachaos/start.h>
#include <pacha/channel.h>
#include <string.h>
#include <stdbool.h>
#include <stdio.h>
#include "jobs.h"
#include "session_credentials.h"

enum notification { INIT_READY = 1, INIT_EXIT, WORKLOAD_EXIT };

struct supervisor {
    struct capsule_service init;
    int events;
    struct jobs jobs;
    const char *name;
};

static int watch(int set, int fd, unsigned condition, uint64_t key)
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
    /* 同じWorkloadでサービスが先に動作していてもPID空間は独立する。 */
    if (job.state != PACHA_JOB_ACTIVE) return PACHA_BUSY;

    s->events = pacha_sys_wait_bind((struct pacha_create){
        PACHA_NO_FD, 0, PACHA_R_CONTROL | PACHA_R_WAIT
    });
    if (s->events < 0) return s->events;
    error = watch(s->events, LPRS_JOB, PACHA_EXITED, WORKLOAD_EXIT);
    if (error) return error;

    /* 初期イメージはsessiondが読取り専用で渡す。子には管理FDを渡さず、所属と
     * 既定Factoryを生成時に設定する。以降のcloneも同じ枝へ入る。 */
    const struct lprs_start *header = (const void *)LPRS_HEADER;
    struct capsule_placement placement = {LPRS_JOB, LPRS_FACTORY};
    struct capsule_blob args[] = {
        {LPRS_HEADER, header, sizeof *header},
        {LPRS_PACKED, (const void *)LPRS_PACKED, ((header->program_size + 7u) & ~7u) + header->loader_size},
    };
    struct capsule_spec spec = {
        .name = header->program[0] ? header->program : "init",
        .elf = (const void *)LPRS_IMAGE, .size = header->image_bytes,
        .inherit_affinity = 1, .placement = &placement,
        .self_rights = PACHA_R_SPAWN | PACHA_R_EXEC | PACHA_R_INSPECT | PACHA_R_SIGNAL,
    };
    unsigned input = PACHA_R_READ | (header->program[0] ? PACHA_R_WAIT : 0);
    if (header->terminal) input = PACHA_R_CALL;
    for (unsigned fd = 0; fd < 3 && !error; ++fd)
        error = capsule_grant(&spec, fd, fd, fd ? PACHA_R_WRITE : input);
    struct pacha_pair pair = {-1, -1};
    int files = -1;
    if (!error && header->program[0]) {
        spec.blobs = args;
        spec.blob_count = header->program_size ? 2 : 1;
    }
    if (!error && header->program[0] && !header->program_size) {
        spec.file_port = LPRS_FILES;
        struct file_credentials ids = initial_credentials(header);
        files = file_connection(&ids);
        error = files < 0 ? files : capsule_grant(&spec, files, spec.file_port, PACHA_R_CALL);
    }
    if (!error && header->program[0]) {
        error = ipc_pair(8, LPRS_CLIENT | PACHA_R_TRANSFER, LPRS_PORT_RIGHTS, &pair);
        if (!error) error = capsule_grant(&spec, pair.first, LPRS_PROCESS, LPRS_CLIENT);
    }
    if (!error && header->control) error = capsule_grant(&spec, CAP_CONTROL, CAP_CONTROL, PACHA_R_CALL);
    if (!error) error = capsule_service_start(&s->init, &spec, NULL, NULL, 0);
    if (files >= 0) pacha_sys_fd_close(files);
    if (pair.first >= 0) pacha_sys_fd_close(pair.first);
    if (!error && header->program[0])
        error = jobs_start(&s->jobs, s->events, s->init.child.task, pair.second, header->terminal);
    if (header->terminal) pacha_sys_fd_close(0);
    if (error) return error;

    /* EXITEDは持続条件。監視の登録前に終了していても取りこぼさない。 */
    error = watch(s->events, s->init.child.task, PACHA_EXITED, INIT_EXIT);
    if (!error) error = watch(s->events, s->init.ready, PACHA_READABLE, INIT_READY);
    if (error) return error;
    struct pacha_range image = {LPRS_IMAGE, (spec.size + 4095) & ~UINT64_C(4095)};
    error = pacha_sys_memory_unmap(PACHA_LIBC_SELF, image);
    if (error) return error;
    return pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){LPRS_HEADER, 4096});
}

static int announce(struct supervisor *s)
{
    int error = capsule_service_ready(&s->init);
    if (error == PACHA_CLOSED) return 0;
    if (error) return error;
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
            uint64_t key = events[i].cookie;
            if (key >= TERMINAL_EVENT && !draining) jobs_event(&s->jobs, key);
            ready |= key == INIT_READY;
            exited |= events[i].cookie == WORKLOAD_EXIT;
        }
        if (draining) {
            if (exited) return 0;
            continue;
        }

        /* 通知の順序によらず、終了が確定したPID 1を準備済みにしない。 */
        struct pacha_task_info info;
        int error = capsule_task_inspect(&s->init.child, &info);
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
        .init = CAPSULE_SERVICE_INIT, .events = PACHA_NO_FD, .name = argv[0],
    };
    int result = 0;
    int error = start_init(&s);
    if (!error) error = monitor(&s, &result);
    /* 監視自体の構築に失敗した場合は、外側のrootがSession全体の終了を待つ。 */
    if (error) pacha_sys_job_terminate(LPRS_JOB, (struct pacha_reason){error, 0});
    if (s.events >= 0) pacha_sys_fd_close(s.events);
    capsule_service_close(&s.init);
    if (error) {
        fprintf(stderr, "lpr_supervisor: %s failed (%d)\n", s.name, error);
        return 1;
    }
    fprintf(stderr, "lpr_supervisor: %s workload exited (%d)\n", s.name, result);
    return result;
}
