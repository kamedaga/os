#include "deployment.h"
#include "../include/policy.h"
#include "../../filed/include/filed/derive.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const unsigned char filed_sandbox[], termd_sandbox[];
extern const size_t filed_length, termd_length;

static struct session *named(const char *name)
{
    if (!*name) return NULL;
    for (struct session *s = sessions; s; s = s->next)
        if (s->deployment && !strcmp(s->deployment->plan.name, name)) return s;
    return NULL;
}

static int valid_name(const char *name)
{
    for (unsigned i = 0; i < CAP_NAME; ++i) {
        unsigned char c = name[i];
        if (!c) return 1;
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
            !(c >= '0' && c <= '9') && c != '-' && c != '_') return 0;
    }
    return 0;
}

/* 設定から名前で選べるのは公開した利用端だけ。管理FDや資格情報発行端は
 * 名前解決に含めず、未知の入力は起動前に拒否する。 */
static int resolve(const struct deployment *d, const char *name)
{
    for (unsigned i = 0; i < MAX_NODES; ++i)
        if (d->nodes[i].name && !strcmp(name, d->nodes[i].name)) return i;
    return -EPERM;
}

static int configure(struct deployment *d, size_t size)
{
    struct cap_plan *p = &d->plan;
    if (p->files > CAP_PARENT || p->terminal > CAP_PARENT ||
        (p->terminal == CAP_SANDBOX) != !!p->ptys) return -EPERM;
    if (p->op != CAP_CREATE && !p->files) {
        if (!p->program_size && !p->program_offset && !p->loader_size)
            return CAP_NEED_PROGRAM;
        uint64_t span = ((p->program_size + 7ull) & ~7ull) + p->loader_size;
        if (!p->program_size || p->program_offset < sizeof *p || p->program_offset % 8 ||
            p->program_offset > size || span > size - p->program_offset) return -EINVAL;
    }
    for (unsigned i = 0; i < MAX_NODES; ++i) {
        d->nodes[i].service = (struct capsule_service)CAPSULE_SERVICE_INIT;
        d->nodes[i].client = -1;
    }
    if (p->files) d->nodes[FILES].name = "filed";
    if (p->terminal) d->nodes[TERMINAL].name = "termd";
    if (p->files == CAP_SANDBOX) {
        d->nodes[FILES].elf = filed_sandbox;
        d->nodes[FILES].size = filed_length;
        d->pending |= 1u << FILES;
    } else if (p->files) d->ready |= 1u << FILES;
    if (p->terminal == CAP_SANDBOX) {
        d->nodes[TERMINAL].elf = termd_sandbox;
        d->nodes[TERMINAL].size = termd_length;
        d->pending |= 1u << TERMINAL;
    } else if (p->terminal) d->ready |= 1u << TERMINAL;
    for (unsigned i = 0; i < CAP_SERVICES; ++i) {
        struct cap_image *image = &p->images[i];
        if (!image->name[0]) continue;
        if (!valid_name(image->name) || resolve(d, image->name) >= 0 ||
            !strcmp(image->name, "filed") || !strcmp(image->name, "termd")) return -EINVAL;
        if (image->offset < sizeof *p || image->offset % 8 || image->offset > size ||
            !image->size || image->size > size - image->offset) return -EINVAL;
        struct node *n = &d->nodes[CUSTOM + i];
        n->name = image->name;
        n->elf = d->payload + (image->offset - sizeof *p);
        n->size = image->size;
        d->pending |= 1u << (CUSTOM + i);
    }
    for (unsigned i = 0; i < CAP_SERVICES; ++i) {
        struct cap_image *image = &p->images[i];
        if (!image->name[0]) continue;
        for (unsigned j = 0; j < CAP_INPUTS; ++j) {
            const char *input = image->inputs[j];
            if (!*input) continue;
            if (!valid_name(input)) return -EINVAL;
            int source = resolve(d, input);
            if (source < 0) return -EPERM;
            d->dependencies[CUSTOM + i] |= 1u << source;
        }
    }
    uint32_t left = d->pending;
    while (left) {
        unsigned next = capsule_runnable(left, ~left, d->dependencies);
        if (!next) return -ELOOP;
        left &= ~next;
    }
    return 0;
}

static int launch_node(struct session *s, unsigned i)
{
    struct deployment *d = s->deployment;
    struct node *n = &d->nodes[i];
    struct capsule_spec spec = {
        .name = n->name, .elf = n->elf, .size = n->size,
        .placement = &s->workload.placement, .inherit_affinity = 1,
    };
    int connection = -1;
    struct capsule_blob policy = {POLICY_ADDRESS, &d->plan.ptys, sizeof d->plan.ptys};
    int rc = 0;
    if (i < CUSTOM) {
        int input = i == FILES ? d->files : d->terminal;
        rc = capsule_grant(&spec, input, POLICY_INPUT, PACHA_R_CALL);
        if (i == FILES) {
            d->plan.layout.uid = d->profile.init.uid;
            d->plan.layout.gid = d->profile.init.gid;
            policy = (struct capsule_blob){POLICY_ADDRESS, &d->plan.layout, sizeof d->plan.layout};
        }
        spec.blobs = &policy;
        spec.blob_count = 1;
    } else {
        const struct cap_image *image = &d->plan.images[i - CUSTOM];
        for (unsigned j = 0; !rc && j < CAP_INPUTS; ++j) {
            if (!image->inputs[j][0]) continue;
            int source = resolve(d, image->inputs[j]);
            if (source < 0) {
                rc = source;
                break;
            }
            int input = d->nodes[source].client;
            if (source == TERMINAL && input < 0) input = d->terminal;
            if (source == FILES) {
                unsigned u = d->profile.init.uid, g = d->profile.init.gid;
                struct file_credentials ids = {
                    .user = {u, u, u, u},
                    .group = {g, g, g, g},
                    .mask = 0022,
                    .security = d->profile.init.security,
                };
                if (connection < 0) connection = file_derive(input < 0 ? d->files : input, &ids);
                input = connection;
            }
            rc = input < 0 ? input : capsule_grant(&spec, input, POLICY_INPUT + j, PACHA_R_CALL);
        }
    }
    struct capsule_port port = {
        POLICY_OUTPUT, 8, PACHA_R_CALL | PACHA_R_TRANSFER, PACHA_R_RECV | PACHA_R_WAIT
    };
    if (!rc) rc = capsule_service_start(&n->service, &spec, &port, &n->client, 1);
    if (connection >= 0) pacha_sys_fd_close(connection);
    uint64_t key = (s->id << COOKIE_BITS) | (SERVICE_EVENT + i * 2);
    if (!rc) rc = capsule_service_watch(events, &n->service, key, key + 1);
    return rc;
}

static int respond(struct session *s, int status)
{
    struct deployment *d = s->deployment;
    struct cap_answer result = {status, d->plan.op, s->id};
    struct pacha_message msg;
    ipc_message(&msg, &result, sizeof result);
    if (!status && d->plan.op != CAP_CREATE) {
        if (d->terminal >= 0) ipc_attach(&msg, d->terminal, PACHA_R_CALL);
        ipc_attach(&msg, d->child_control, PACHA_R_CALL);
        ipc_attach(&msg, s->env.placement.job, PACHA_R_WAIT | PACHA_R_INSPECT);
    }
    int rc = pacha_sys_ipc_reply(s->pending_reply, msg);
    if (rc) pacha_sys_fd_close(s->pending_reply);
    s->pending_reply = -1;
    return rc;
}

void deployment_fail(struct session *s, int reason)
{
    if (s->pending_reply >= 0) respond(s, reason < 0 ? reason : -EIO);
}

static void advance(struct session *s)
{
    struct deployment *d = s->deployment;
    unsigned next = capsule_runnable(d->pending, d->ready, d->dependencies);
    while (next) {
        unsigned i = __builtin_ctz(next);
        int rc = launch_node(s, i);
        if (rc) {
            terminate(s, rc);
            return;
        }
        next &= next - 1;
        d->pending &= ~(1u << i);
    }
    for (unsigned i = 0; i < MAX_NODES; ++i)
        if (d->nodes[i].name && !(d->ready & (1u << i))) return;

    if (d->nodes[FILES].client >= 0) d->files = d->nodes[FILES].client;
    if (d->nodes[TERMINAL].client >= 0) d->terminal = d->nodes[TERMINAL].client;
    if (!s->shared_budget && d->local.control < 0) {
        int rc = local_start(&d->local, s, d->files, d->terminal);
        if (rc) {
            fprintf(stderr, "sessiond: local manager launch failed (%d)\n", rc);
            terminate(s, rc);
        }
        return;
    }
    s->state = SESSION_PREPARED;
    /* 子へのコピー後は、常駐する環境に起動時のELFを残さない。 */
    if (!s->packed) {
        free(d->payload);
        d->payload = NULL;
    }
    if (d->plan.op == CAP_CREATE) s->deadline = PACHA_FOREVER;
    if (respond(s, 0)) terminate(s, PACHA_CANCELLED);
}

void deployment_event(struct session *s, unsigned event)
{
    if (!s->deployment || s->state == SESSION_STOPPING) return;
    if (event == LOCAL_READY) {
        struct local_manager *local = &s->deployment->local;
        int rc = capsule_service_ready(&local->service);
        if (rc) terminate(s, rc);
        else {
            s->deployment->child_control = local->control;
            advance(s);
        }
        return;
    }
    if (event == LOCAL_EXIT) {
        struct pacha_job_info job;
        if (!pacha_sys_job_query(s->workload.placement.job, &job) && job.state == PACHA_JOB_ACTIVE)
            terminate(s, PACHA_CLOSED);
        return;
    }
    unsigned i = (event - SERVICE_EVENT) / 2;
    if (i >= MAX_NODES) return;
    /* 初期化中のFileDは名前空間を構築できなければerrnoを返して終了する。 */
    if (i == FILES && !(s->deployment->ready & (1u << FILES)) && (event & 1)) {
        struct pacha_task_info info;
        int reason = -EIO;
        if (!capsule_task_inspect(&s->deployment->nodes[i].service.child, &info) &&
            info.result > 0 && info.result < 4096)
            reason = -info.result;
        terminate(s, reason);
        return;
    }
    if (event & 1) {
        struct pacha_job_info job;
        if (!pacha_sys_job_query(s->workload.placement.job, &job) && job.state == PACHA_JOB_ACTIVE)
            terminate(s, PACHA_CLOSED);
        return;
    }
    struct deployment *d = s->deployment;
    int rc = capsule_service_ready(&d->nodes[i].service);
    /* READY端が先に閉じた場合も、終了通知で失敗理由を取得する。 */
    if (i == FILES && rc == PACHA_CLOSED) return;
    if (rc) terminate(s, rc);
    else {
        d->ready |= 1u << i;
        advance(s);
    }
}

int deployment_enter(struct session *s, int input)
{
    struct deployment *d = s->deployment;
    if (s->state != SESSION_PREPARED || d->plan.op == CAP_CREATE) return PACHA_BUSY;
    if ((d->terminal >= 0) != (input >= 0)) return PACHA_INVALID;
    int rc;
    if (input >= 0) {
        rc = launch(events, s, input, d->files, 1);
    } else {
        /* 端末なしでも管理端は保持し、標準入力だけをEOFにする。 */
        struct pacha_pair pipe;
        struct pacha_pair_create create = {
            {{-1, 0, PACHA_R_READ | PACHA_R_WAIT | PACHA_R_TRANSFER}, 64}, PACHA_R_WRITE
        };
        rc = pacha_sys_io_pipe(create, &pipe);
        if (!rc) {
            rc = launch(events, s, pipe.first, d->files, 0);
            pacha_sys_fd_close(pipe.first);
            pacha_sys_fd_close(pipe.second);
        }
    }
    if (rc) terminate(s, rc);
    else {
        s->state = SESSION_STARTING;
        s->deadline = now() + s->profile->timeout_ns;
    }
    return rc;
}

void deployment_close(struct session *s)
{
    struct deployment *d = s->deployment;
    if (!d) return;
    local_close(&d->local);
    for (unsigned i = 0; i < MAX_NODES; ++i) {
        capsule_service_close(&d->nodes[i].service);
        if (d->nodes[i].client >= 0) pacha_sys_fd_close(d->nodes[i].client);
    }
    free(d->payload);
    free(d);
}

/* execは既存環境の予算を使う。終了時に止めるのは今回のPID空間だけで、
 * 既存の標準サーバーと他のexecは動作を継続する。 */
static int prepare_exec(struct session *s, const struct session *owner)
{
    struct pacha_create job = {-1, 0, SESSIONS_JOB_RIGHTS};
    s->shared_budget = 1;
    int fd = pacha_sys_job_create(owner->workload.placement.job, job);
    if (fd < 0) return fd;
    s->env.placement.job = fd;
    fd = pacha_sys_job_create(fd, job);
    if (fd < 0) return fd;
    s->workload.placement.job = fd;
    /* 親Jobの終了はこのJobの終了後。起動中だけ親のFDを借りる。 */
    s->supervisor_factory = owner->supervisor_factory;
    s->workload.placement.factory = owner->workload.placement.factory;
    return watch(events, s->env.placement.job, PACHA_EXITED, s->id, SESSION_EXIT);
}

static int build(struct deployment *d, size_t bytes, struct ipc_inbox *box)
{
    struct cap_plan *p = &d->plan;
    if (!p->name[0] || named(p->name)) return -EEXIST;
    if (!p->program[0] || p->program[0] != '/' || p->program[sizeof p->program - 1] ||
        p->arguments[sizeof p->arguments - 1] || p->arguments[sizeof p->arguments - 2])
        return -EINVAL;
    if (p->bytes > UINT32_MAX || p->pages > UINT32_MAX) return -EOVERFLOW;
    struct session *parent = named(p->parent);
    if (p->parent[0] && (!parent || parent->state != SESSION_PREPARED ||
        parent->deployment->plan.op != CAP_CREATE)) return -ENOENT;
    d->local = (struct local_manager){CAPSULE_SERVICE_INIT, -1, -1};
    const struct local_info *here = local_info();
    d->files = FILES_GRANT;
    d->terminal = PTMX_GRANT;
    if (p->op == CAP_EXEC) {
        if (!parent) return -ENOENT;
        for (unsigned i = 0; i < CAP_SERVICES; ++i)
            if (p->images[i].name[0]) return -EPERM;
        d->child_control = parent->deployment->local.control;
        p->files = p->terminal = CAP_PARENT;
    }
    /* 明示したdirectはsessiondが委譲する。省略時は親の利用端を共有する。 */
    if (p->files == CAP_PARENT || p->terminal == CAP_PARENT) {
        if (!parent) return -EINVAL;
        if (p->files == CAP_PARENT) d->files = parent->deployment->files;
        if (p->terminal == CAP_PARENT) d->terminal = parent->deployment->terminal;
        if (d->files < 0) p->files = CAP_NONE;
        if (d->terminal < 0) p->terminal = CAP_NONE;
    }
    /* 空いたFD番号が別用途に再利用されても、未委譲の端点は選択させない。 */
    if (here && ((p->files && !here->files) || (p->terminal && !here->terminal))) return -EPERM;
    if (!p->files) d->files = -1;
    if (!p->terminal) d->terminal = -1;
    if (p->guest_fd) {
        if (p->op == CAP_CREATE || !p->files) {
            return -EOPNOTSUPP;
        }
        if (p->guest_fd < 3 || (!p->ticket.first && !p->ticket.second)) {
            return -EINVAL;
        }
    }
    int rc = configure(d, bytes);
    if (rc) return rc;
    d->profile = profiles[0];
    if (!d->profile.desktop) return -EPERM;
    struct profile *profile = &d->profile;
    profile->init.guest_fd = p->guest_fd;
    profile->init.ticket = p->ticket;
    profile->name = p->name;
    memcpy(profile->init.program, p->program, sizeof p->program);
    memcpy(profile->init.arguments, p->arguments, sizeof p->arguments);
    /* ネスト時の既定値は、監督役の確保後に残る親予算の半分を上限にする。 */
    if (p->op != CAP_EXEC && (parent || here) && (!p->pages || !p->bytes)) {
        struct pacha_budget_info b;
        if (pacha_sys_factory_query(parent ? parent->workload.placement.factory : SESSIONS_POOL, &b)) return -EPERM;
        uint64_t pages = b.limit.pages - b.used.pages - b.pending.pages - b.delegated.pages;
        uint64_t bytes = b.limit.bytes - b.used.bytes - b.pending.bytes - b.delegated.bytes;
        if (pages <= profile->supervisor.pages || bytes <= profile->supervisor.bytes + 8192)
            return -EDQUOT;
        pages = (pages - profile->supervisor.pages) / 2;
        bytes = (bytes - profile->supervisor.bytes - 8192) / 2;
        if (!p->pages && pages < profile->workload.pages) profile->workload.pages = pages;
        if (!p->bytes && bytes < profile->workload.bytes) profile->workload.bytes = bytes;
    }
    if (p->pages) profile->workload.pages = p->pages;
    if (p->bytes) profile->workload.bytes = p->bytes;
    if ((rc = reserve_files(MAX_NODES * 3))) return rc;
    struct session *s = new_session(profile);
    if (!s) return -ENOMEM;
    if (parent) s->parent = parent->workload.placement;
    if (!p->files && p->op != CAP_CREATE) {
        profile->init.program_size = p->program_size;
        profile->init.loader_size = p->loader_size;
        s->packed = d->payload + (p->program_offset - sizeof *p);
    }
    rc = p->op == CAP_EXEC ? prepare_exec(s, parent) : prepare(events, s);
    if (rc) {
        collect(s);
        free(s);
        return rc == PACHA_QUOTA ? -EDQUOT : -EIO;
    }
    s->deployment = d;
    s->next = sessions;
    sessions = s;
    s->state = SESSION_PREPARING;
    s->deadline = now() + profile->timeout_ns;
    s->pending_reply = box->delivery.reply;
    box->delivery.reply = -1;
    advance(s);
    return 0;
}

static int manage(struct deployment *d, size_t bytes, struct ipc_inbox *box)
{
    struct cap_plan *p = &d->plan;
    p->output[0] = 0;
    if (!valid_name(p->name) || !valid_name(p->parent)) return -EINVAL;
    switch (p->op) {
    case CAP_CREATE: case CAP_RUN: case CAP_EXEC:
        return build(d, bytes, box);
    case CAP_LIST: case CAP_TREE: case CAP_INSPECT:
        return describe(p);
    case CAP_STOP: case CAP_DESTROY: {
        struct session *s = named(p->name);
        if (!s) return -ENOENT;
        if (p->op == CAP_STOP && s->deployment->plan.op == CAP_CREATE) {
            for (struct session *child = sessions; child; child = child->next)
                if (child->shared_budget && !strcmp(child->deployment->plan.parent, p->name))
                    terminate(child, PACHA_CANCELLED);
        } else terminate(s, PACHA_CANCELLED);
        return 0;
    }
    default:
        return -EPERM;
    }
}

void deployment_request(struct ipc_inbox *box, int query)
{
    const struct pacha_message *msg = &box->delivery.message;
    struct cap_command cmd;
    memcpy(&cmd, msg->data, sizeof cmd);
    struct cap_answer result = {.status = -EPERM};
    if (cmd.op == CAP_COMMAND && msg->count == 1 && msg->rights[0] == CAP_BUFFER_RIGHTS) {
        struct cap_plan *shared = cap_map(msg->fd[0], cmd.size);
        if (shared) {
            /* 検証中に要求が書き換わっても、検証したコピーだけを起動に使う。 */
            size_t length = cmd.size - sizeof *shared;
            struct deployment *d = calloc(1, sizeof *d);
            result.status = -ENOMEM;
            if (d) d->payload = malloc(length);
            if (!d || (!d->payload && length)) {
                free(d);
            } else {
                memcpy(&d->plan, shared, sizeof d->plan);
                if (length) memcpy(d->payload, shared + 1, length);
                result.op = d->plan.op;
                result.status = query && result.op != CAP_TREE ? -EPERM : manage(d, cmd.size, box);
                if (box->delivery.reply >= 0) {
                    memcpy(shared->output, d->plan.output, sizeof d->plan.output);
                    free(d->payload);
                    free(d);
                }
            }
            cap_unmap(shared, cmd.size);
        }
    }
    if (box->delivery.reply >= 0) {
        struct pacha_message reply;
        ipc_message(&reply, &result, sizeof result);
        ipc_reply(box, &reply);
    }
}
