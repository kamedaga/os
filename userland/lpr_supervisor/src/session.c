#include "../include/lpr_supervisor/session.h"
#include <pacha/capsule.h>
#include "policy.h"
#include "terminal.h"
#include "../../termd/include/termd/delegate.h"
#include <pachaos/start.h>
#include <pacha/channel.h>
#include <string.h>
#include <sys/random.h>
#include <stdbool.h>
#include <stdio.h>
#include "jobs.h"
#include "session_credentials.h"
#include "../../filed/include/filed/wire.h"

struct supervisor {
    struct capsule_service init;
    int events;
    struct jobs jobs;
    const char *name;
    bool report_lifecycle;
};

static int watch(int set, int fd, unsigned condition, uint64_t key)
{
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD, .fd = fd, .conditions = condition,
        .flags = PACHA_ONESHOT, .cookie = key,
    };
    return pacha_sys_wait_control(set, add);
}

/* 独立した PID 1 を起動するたびに生成し、全プロセスで同じ UUID を読む。 */
static void init_boot_id(char id[37])
{
    unsigned char data[16];
    if (getrandom(data, sizeof data, 0) != sizeof data) return;
    data[6] = (data[6] & 0x0f) | 0x40;
    data[8] = (data[8] & 0x3f) | 0x80;
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < sizeof data; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) *id++ = '-';
        *id++ = hex[data[i] >> 4];
        *id++ = hex[data[i] & 15];
    }
    *id = 0;
}

static int start_init(struct supervisor *s)
{
    struct pacha_job_info job;
    int error = pacha_sys_job_query(LPRS_JOB, &job);
    if (error) return error;
    /* 同じWorkloadでサービスが先に動作していてもPID空間は独立する。 */
    if (job.state != PACHA_JOB_ACTIVE) return PACHA_BUSY;

    /* 初期の管理端が多い Desktop でも、資格情報と FileD 利用端を
     * 保持したまま PID 1、準備通知、端末の監視を組み立てられるようにする。 */
    error = file_reserve_fds(12);
    if (error) return error;

    s->events = pacha_sys_wait_bind((struct pacha_create){
        PACHA_NO_FD, 0, PACHA_R_CONTROL | PACHA_R_WAIT
    });
    if (s->events < 0) return s->events;
    error = watch(s->events, LPRS_JOB, PACHA_EXITED, WORKLOAD_EXIT);
    if (error) return error;

    /* 初期イメージはsessiondが読取り専用で渡す。子には管理FDを渡さず、所属と
     * 既定Factoryを生成時に設定する。以降のcloneも同じ枝へ入る。 */
    const struct lprs_start *header = (const void *)LPRS_HEADER;
    /* 対話コマンドの出力に起動・終了ログが混ざらないようにする。 */
    s->report_lifecycle = header->report_lifecycle;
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
    error = grant_stdio(&spec, header->terminal, header->program[0] != 0);

    if (!error && header->input)
        error = capsule_grant(&spec, LPRS_INPUT, LPRS_INPUT, PACHA_R_CALL);
    if (!error && header->gpu)
        error = capsule_grant(&spec, LPRS_GPU_RENDER, LPRS_GPU_RENDER, PACHA_R_CALL);
    if (!error && header->gpu == 2)
        error = capsule_grant(&spec, LPRS_GPU_PRIMARY, LPRS_GPU_PRIMARY, PACHA_R_CALL);
    struct pacha_pair pair = {-1, -1};
    int files = -1, names_fd = -1;
    struct lprs_names *names = NULL;
    struct credentials *ids = NULL;
    if (!error && header->program[0]) {
        ids = initial_credentials(header);
        if (!ids) {
            return PACHA_NO_MEMORY;
        }
        const char *context = ids->ids->security.context;
        error = policy_init(context);
        if (!error && header->terminal) {
            error = policy_check(context, TERM_SLAVE_CONTEXT, "chr_file", "open");
        }
        spec.blobs = args;
        spec.blob_count = header->program_size ? 2 : 1;
    }
    if (!error && header->program[0] && !header->program_size) {
        spec.file_port = LPRS_FILES;
        files = file_connection(ids);
        error = files < 0 ? files : capsule_grant(&spec, files, spec.file_port, PACHA_R_CALL);
    }
    if (!error && header->program[0]) {
        struct pacha_alloc alloc = {
            {PACHA_NO_FD, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER}, 4096};
        int nfd = pacha_sys_memory_create(alloc);
        if (nfd >= 0) {
            struct pacha_mapping map = {
                .source = nfd, .address = 0x52000000, .bytes = 4096,
                .protection = PACHA_VM_READ | PACHA_VM_WRITE,
                .ceiling = PACHA_VM_READ | PACHA_VM_WRITE,
                .placement = PACHA_HINT,
            };
            struct pacha_value addr;
            if (!pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1},
                                      &addr, 1)) {
                names_fd = nfd;
                names = (struct lprs_names *)addr.value;
                *names = (struct lprs_names){.hostname = "pachaos", .interrupt_state = 1};
                init_boot_id(names->boot_id);
                error = capsule_grant(&spec, nfd, LPRS_NAMES, PACHA_R_READ);
            } else {
                pacha_sys_fd_close(nfd);
            }
        }
    }
    if (!error && header->program[0]) {
        error = ipc_pair(8, LPRS_CLIENT | PACHA_R_TRANSFER, LPRS_PORT_RIGHTS, &pair);
        if (!error) {
            error = capsule_grant(&spec, pair.first, LPRS_PROCESS, LPRS_CLIENT);
        }
    }
    if (!error) {
        error = capsule_service_start(&s->init, &spec, NULL, NULL, 0);
    }
    if (files >= 0) {
        pacha_sys_fd_close(files);
    }
    if (pair.first >= 0) {
        pacha_sys_fd_close(pair.first);
    }
    if (!error && header->program[0]) {
        error = jobs_start(&s->jobs, s->events, s->init.child.task, pair.second,
                           header->terminal, files >= 0, ids);
        s->jobs.network = header->network;
        s->jobs.control = header->control;
        s->jobs.ptmx = header->ptmx;
        s->jobs.names_fd = names_fd;
        s->jobs.names = names;
    }
    release_credentials(ids);

    if (error) return error;

    /* EXITEDは持続条件。監視の登録前に終了していても取りこぼさない。 */
    error = watch(s->events, s->init.child.task, PACHA_EXITED, INIT_EXIT);
    if (!error) error = watch(s->events, s->init.ready, PACHA_READABLE, INIT_READY);
    if (error) return error;
    /* 特権 exec のときも起動元が渡した LPR だけを使用する。 */
    if (header->program[0] && !header->program_size) {
        s->jobs.init_task = &s->init.child.task;
        return 0;
    }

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
    if (s->report_lifecycle) {
        fprintf(stderr, "lpr_supervisor: %s PID 1 ready\n", s->name);
    }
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
            if (key >= PROCESS_BASE && !draining) {
                jobs_event(&s->jobs, key);
            }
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
    if (s.report_lifecycle) {
        fprintf(stderr, "lpr_supervisor: %s workload exited (%d)\n", s.name, result);
    }
    return result;
}
