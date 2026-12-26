#include "topology.h"
#include "../../termd/include/termd/client_native.h"
#include "../../termd/include/termd/delegate.h"
#include "../include/policy.h"
#include "../../filed/include/filed/derive.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const unsigned char filed_sandbox[], termd_sandbox[], netd_sandbox[];
extern const size_t filed_length, termd_length, netd_length;

static struct user_resources *users;

/* Linux 資格情報を持たない管理クライアントを UID 0 と混同しない。 */
static struct user_resources native;

static struct user_resources *resources_for(uint32_t uid)
{
    for (struct user_resources *user = users; user; user = user->next) {
        if (user->uid == uid) {
            return user;
        }
    }
    struct user_resources *user = calloc(1, sizeof *user);
    if (!user) {
        return NULL;
    }
    user->uid = uid;
    user->next = users;
    users = user;
    return user;
}

static void release_empty_user(struct user_resources *user)
{
    if (!user || user == &native || user->deployments || user->lans || user->outlets) {
        return;
    }
    struct user_resources **slot = &users;
    while (*slot != user) {
        slot = &(*slot)->next;
    }
    *slot = user->next;
    free(user);
}

static void free_plan(struct deployment *d)
{
    release_empty_user(d->owner);
    kobox_clear_key(&d->plan.outlet);
    free(d->identity);
    free(d->payload);
    free(d);
}

static struct session *named(const struct user_resources *owner, const char *name)
{
    if (!*name) {
        return NULL;
    }
    for (struct deployment *d = owner->deployments; d; d = d->next) {
        if (!strcmp(d->plan.name, name)) {
            return d->session;
        }
    }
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
    if (p->files > CAP_PARENT || p->terminal > CAP_PARENT || p->network > CAP_PARENT ||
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
    if (p->network == CAP_SANDBOX) {
        d->nodes[NETWORK].name = "netd";
        d->nodes[NETWORK].elf = netd_sandbox;
        d->nodes[NETWORK].size = netd_length;
        d->pending |= 1u << NETWORK;
    }
    for (unsigned i = 0; i < CAP_SERVICES; ++i) {
        struct cap_image *image = &p->images[i];
        if (!image->name[0]) continue;
        if (!valid_name(image->name) || resolve(d, image->name) >= 0 ||
            !strcmp(image->name, "filed") || !strcmp(image->name, "termd") ||
            !strcmp(image->name, "netd")) {
            return -EINVAL;
        }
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
            /* netd の管理端は資格情報を発行する Supervisor にだけ渡す。 */
            if (source < 0 || source == NETWORK) return -EPERM;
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
    if (i == NETWORK) {
        connection = isolated_network(d);
        if (connection < 0) {
            return connection;
        }
        rc = capsule_grant(&spec, connection, POLICY_INPUT, PACHA_R_CALL);
    } else if (i < CUSTOM) {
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
                if (connection < 0) {
                    int issuer = input < 0 ? d->files : input;
                    connection = file_derive(issuer, d->identity);
                }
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

/* CLI には入出力と今回の Job の終了待ちだけを返す。
 * 子 sessiond の管理端は Supervisor にだけ渡す。 */
static int respond(struct session *s, int status, const struct pacha_message *streams)
{
    struct deployment *d = s->deployment;
    struct cap_answer result = {status, d->plan.op, s->id};
    struct pacha_message msg;
    ipc_message(&msg, &result, sizeof result);
    if (streams) {
        for (unsigned i = 0; i < streams->count; ++i) {
            ipc_attach(&msg, streams->fd[i], streams->rights[i]);
        }
        ipc_attach(&msg, s->env.placement.job, PACHA_R_WAIT | PACHA_R_INSPECT);
    }
    int rc = ipc_send(s->pending_reply, &msg);
    pacha_sys_fd_close(s->pending_reply);
    s->pending_reply = -1;
    return rc;
}

void deployment_started(struct session *s)
{
    if (s->deployment && s->deployment->plan.detached && respond(s, 0, NULL)) {
        terminate(s, PACHA_CANCELLED);
    }
}

void deployment_fail(struct session *s, int reason)
{
    if (s->pending_reply >= 0) respond(s, reason < 0 ? reason : -EIO, NULL);
}

static void start_program(struct session *s);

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
    if (d->nodes[NETWORK].client >= 0) {
        d->network = d->nodes[NETWORK].client;
    }
    s->network = d->network;
    if (!s->shared_budget && d->local.control < 0) {
        int rc = local_start(&d->local, s, d->files, d->terminal);
        if (rc) {
            fprintf(stderr, "sessiond: local manager launch failed (%d)\n", rc);
            terminate(s, rc);
        }
        return;
    }
    s->state = SESSION_PREPARED;
    if (d->plan.op != CAP_CREATE) {
        start_program(s);
        return;
    }

    free(d->payload);
    d->payload = NULL;
    s->deadline = PACHA_FOREVER;
    if (respond(s, 0, NULL)) {
        terminate(s, PACHA_CANCELLED);
    }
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

static int open_terminal(int port, int pair[2])
{
    struct term_request request = {
        .operation = TERM_OPEN,
        .command = TERM_DELEGATE_MASTER,
    };
    struct term_reply reply;
    return term_exchange(port, &request, &reply, pair);
}

static int make_pipe(struct pacha_pair *pipe)
{
    struct pacha_pair_create create = {
        {{-1, 0, PACHA_R_READ | PACHA_R_WAIT | PACHA_R_TRANSFER}, PACHA_IO_BYTES},
        PACHA_R_WRITE | PACHA_R_WAIT | PACHA_R_TRANSFER,
    };
    return pacha_sys_io_pipe(create, pipe) ? -EMFILE : 0;
}

static void start_program(struct session *s)
{
    struct deployment *d = s->deployment;
    struct pacha_message streams = {0};
    struct pacha_pair input = {-1, -1}, output = {-1, -1};
    struct pacha_pair diagnostic = {-1, -1};
    int tty[2] = {-1, -1};
    bool terminal = d->terminal >= 0 && !d->plain && !d->plan.detached;
    int error;
    if (terminal) {
        error = open_terminal(d->terminal, tty);
        if (!error) {
            ipc_attach(&streams, tty[0], PACHA_R_CALL | PACHA_R_WAIT);
        }
    } else {
        error = make_pipe(&input);
        if (!error && !d->plan.detached) {
            error = make_pipe(&output);
            if (!error) {
                error = make_pipe(&diagnostic);
            }
            if (!error) {
                /* 端末なしの SSH でも標準エラーを要求元だけに返す。 */
                ipc_attach(&streams, output.first, PACHA_R_READ | PACHA_R_WAIT);
                ipc_attach(&streams, input.second, PACHA_R_WRITE | PACHA_R_WAIT);
                ipc_attach(&streams, diagnostic.first, PACHA_R_READ | PACHA_R_WAIT);
            }
        }
    }

    if (!error) {
        s->control = d->plan.detached ? -1 : d->child_control;
        s->output = output.second;
        s->diagnostic = diagnostic.second;
        error = launch(events, s, terminal ? tty[1] : input.first, d->files, terminal);
        s->control = -1;
        s->output = -1;
        s->diagnostic = -1;
    }
    if (!error) {
        s->state = SESSION_STARTING;
        s->deadline = now() + s->profile->timeout_ns;
        /* 常駐時は標準入力を EOF とし、Supervisor の準備完了まで返信を保留する。 */
        if (!d->plan.detached && respond(s, 0, &streams)) {
            error = PACHA_CANCELLED;
        }
    }

    int files[] = {
        tty[0], tty[1], input.first, input.second,
        output.first, output.second, diagnostic.first, diagnostic.second,
    };
    for (unsigned i = 0; i < sizeof files / sizeof *files; ++i) {
        if (files[i] >= 0) {
            pacha_sys_fd_close(files[i]);
        }
    }
    if (error) {
        terminate(s, error);
    }
}

void deployment_close(struct session *s)
{
    struct deployment *d = s->deployment;
    if (!d) return;

    struct deployment **slot = &d->owner->deployments;
    while (*slot != d) {
        slot = &(*slot)->next;
    }
    *slot = d->next;

    local_close(&d->local);
    network_close(d);
    for (unsigned i = 0; i < MAX_NODES; ++i) {
        capsule_service_close(&d->nodes[i].service);
        if (d->nodes[i].client >= 0) pacha_sys_fd_close(d->nodes[i].client);
    }
    free_plan(d);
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

/* 起動設定は Linux 側から書き換えられる。資格情報は Supervisor が別に
 * 添付した Memory からだけ読み、非同期の起動中も有効なコピーを保持する。 */
static int copy_identity(struct deployment *d, const struct pacha_message *request,
                         uint32_t groups)
{
    if (request->count != 2 || request->rights[1] != PACHA_R_READ) {
        return -EPERM;
    }

    const struct file_credentials *source = credential_view(request->fd[1], groups);
    if (!source) {
        return -EINVAL;
    }
    size_t size = credential_bytes(groups);
    struct file_credentials *ids = malloc(size);
    if (ids) {
        memcpy(ids, source, size);
    }
    credential_unmap(source, groups);
    if (!ids) {
        return -ENOMEM;
    }
    d->identity = ids;
    if (ids->count != groups || !ids->security.context[0] ||
        !memchr(ids->security.context, 0, FILE_CONTEXT_BYTES)) {
        return -EINVAL;
    }

    return 0;
}

/* プロファイルは上限として使う。既存の Capsule への exec でも、
 * 作成時に落とした権限や no_new_privs による制限を維持する。 */
static void prepare_identity(struct deployment *d, const struct deployment *parent)
{
    struct file_credentials *ids = d->identity;
    struct lprs_start *start = &d->profile.init;
    struct linux_caps *caps = &ids->caps;
    caps->bounding &= start->bounding;
    if (parent) {
        caps->bounding &= parent->identity->caps.bounding;
        caps->no_new_privs |= parent->identity->caps.no_new_privs;
    }
    caps->permitted &= start->permitted & caps->bounding;
    caps->effective &= start->effective & caps->permitted;
    caps->inheritable &= caps->bounding;
    caps->ambient &= caps->permitted & caps->inheritable;
    ids->labels = (struct process_labels){0};
    strcpy(ids->labels.previous, ids->security.context);
    memset(ids->security.fscreate, 0, sizeof ids->security.fscreate);

    start->uid = ids->user.effective;
    start->gid = ids->group.effective;
    start->security = ids->security;
    start->bounding = caps->bounding;
    start->permitted = caps->permitted;
    start->effective = caps->effective;
    start->inherited_identity = 1;
}

/* 設定の中の名前を一つでも調べる前に所有者を確定する。
 * query_uid は親だけが保持する照会端でのみ受け付ける。 */
static int select_owner(struct deployment *d, const struct pacha_message *request,
                        const struct cap_command *command, int query)
{
    if (query) {
        if (d->plan.op != CAP_TREE) {
            return -EPERM;
        }
        d->owner = resources_for(command->query_uid);
    } else if (request->count == 2) {
        int error = copy_identity(d, request, command->groups);
        if (error) {
            return error;
        }
        d->owner = resources_for(d->identity->user.effective);
    } else {
        d->owner = &native;
    }
    return d->owner ? 0 : -ENOMEM;
}

static int build(struct deployment *d, size_t bytes, int *completion)
{
    struct cap_plan *p = &d->plan;
    if (p->detached && p->op != CAP_EXEC) {
        return -EINVAL;
    }
    d->network_manager = -1;
    for (unsigned i = 0; i < CAP_INTERFACES; ++i) {
        d->links[i] = -1;
    }
    int validation = validate_network(d->owner, p, bytes);
    if (validation) {
        return validation;
    }
    if (!p->name[0] || named(d->owner, p->name)) return -EEXIST;
    if (!p->program[0] || p->program[0] != '/' || p->program[sizeof p->program - 1] ||
        p->arguments[sizeof p->arguments - 1] || p->arguments[sizeof p->arguments - 2])
        return -EINVAL;
    if (p->bytes > UINT32_MAX || p->pages > UINT32_MAX) return -EOVERFLOW;
    struct session *parent = named(d->owner, p->parent);
    if (p->parent[0] && (!parent || parent->state != SESSION_PREPARED ||
        parent->deployment->plan.op != CAP_CREATE)) return -ENOENT;
    d->local = (struct local_manager){CAPSULE_SERVICE_INIT, -1, -1};
    const struct local_info *here = local_info();
    d->files = FILES_GRANT;
    d->terminal = PTMX_GRANT;
    d->network = network_grant;
    if (p->op == CAP_EXEC) {
        if (!parent) return -ENOENT;
        for (unsigned i = 0; i < CAP_SERVICES; ++i)
            if (p->images[i].name[0]) return -EPERM;
        d->child_control = parent->deployment->local.control;
        p->files = p->terminal = p->network = CAP_PARENT;
    }
    if (p->network == CAP_PARENT) {
        if (parent) {
            d->network = parent->deployment->network;
        } else {
            p->network = CAP_DIRECT;
        }
        if (d->network < 0) {
            p->network = CAP_NONE;
        }
    }
    if (p->network == CAP_NONE) {
        d->network = -1;
    } else if (d->network < 0) {
        return -EPERM;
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
    if (!d->profile.desktop || !d->identity || *completion < 0) {
        return -EPERM;
    }
    prepare_identity(d, parent ? parent->deployment : NULL);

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
    if ((rc = reserve_files(MAX_NODES * 3 + p->interface_count + 1))) return rc;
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
    d->session = s;
    d->next = d->owner->deployments;
    d->owner->deployments = d;
    s->next = sessions;
    sessions = s;
    s->state = SESSION_PREPARING;
    s->deadline = now() + profile->timeout_ns;
    s->pending_reply = *completion;
    *completion = -1;
    advance(s);
    return 0;
}

static int manage(struct deployment *d, size_t bytes, int *completion)
{
    struct cap_plan *p = &d->plan;
    struct user_resources *owner = d->owner;
    if (!valid_name(p->name) || !valid_name(p->parent)) return -EINVAL;
    if (!valid_name(p->uplink.name) || !valid_name(p->provide)) return -EINVAL;
    if (!valid_name(p->group.name)) {
        return -EINVAL;
    }
    int error = topology_validate(owner, p);
    if (error) {
        return error;
    }
    switch (p->op) {
    case CAP_CREATE: case CAP_RUN: case CAP_EXEC:
        return build(d, bytes, completion);
    case CAP_NETWORK_TREE:
        return topology_tree(owner, p);
    case CAP_NETWORK_DOWN:
        return topology_down(owner, p);
    case CAP_EXIT_CREATE:
    case CAP_EXIT_DESTROY:
    case CAP_EXIT_LIST:
        return uplink_command(owner, p);
    case CAP_LAN_CREATE:
    case CAP_LAN_DESTROY:
    case CAP_LAN_LIST:
        return lan_command(owner, p);
    case CAP_LIST: case CAP_TREE: case CAP_INSPECT:
        return describe(owner, p);
    case CAP_STOP: case CAP_DESTROY: {
        struct session *s = named(owner, p->name);
        if (!s) return -ENOENT;
        if (p->op == CAP_STOP && s->deployment->plan.op == CAP_CREATE) {
            for (struct deployment *child = owner->deployments; child; child = child->next) {
                if (child->session->shared_budget && !strcmp(child->plan.parent, p->name)) {
                    terminate(child->session, PACHA_CANCELLED);
                }
            }
        } else terminate(s, PACHA_CANCELLED);
        return 0;
    }
    default:
        return -EPERM;
    }
}

static void submit_plan(const struct pacha_message *msg, int query, struct cap_plan *shared,
                        const struct cap_command *cmd, struct cap_answer *result, int *completion)
{
    size_t bytes = cmd->size;
    struct deployment *d = calloc(1, sizeof *d);
    if (!d) {
        result->status = -ENOMEM;
        return;
    }
    memcpy(&d->plan, shared, sizeof d->plan);
    kobox_clear_key(&shared->outlet);
    size_t length = bytes - sizeof *shared;
    if (length) {
        d->payload = malloc(length);
        if (!d->payload) {
            result->status = -ENOMEM;
            free_plan(d);
            return;
        }
        memcpy(d->payload, shared + 1, length);
    }

    result->op = d->plan.op;
    d->plan.output[0] = 0;
    d->plain = cmd->plain;
    result->status = select_owner(d, msg, cmd, query);
    int original = *completion;
    if (!result->status) {
        result->status = manage(d, bytes, completion);
    }
    if (original >= 0 && *completion < 0) {
        /* 起動完了時に返信する。以降は session が d を所有する。 */
        return;
    }
    memcpy(shared->output, d->plan.output, sizeof d->plan.output);
    free_plan(d);
}

static struct cap_answer execute_plan(const struct pacha_message *msg, int query, int *completion)
{
    struct cap_command command;
    memcpy(&command, msg->data, sizeof command);
    struct cap_answer result = {.status = -EPERM};
    if (command.op != CAP_COMMAND || msg->rights[0] != CAP_BUFFER_RIGHTS) {
        return result;
    }

    struct cap_plan *shared = cap_map(msg->fd[0], command.size);
    if (shared) {
        submit_plan(msg, query, shared, &command, &result, completion);
        cap_unmap(shared, command.size);
    }
    return result;
}

/* native の同期呼出と親からの照会には起動用の返信端を渡さない。 */
void deployment_request(struct ipc_inbox *box, int query)
{
    const struct pacha_message *msg = &box->delivery.message;
    struct cap_answer result = {.status = -EPERM};
    int completion = -1;
    if (msg->count == 1) {
        result = execute_plan(msg, query, &completion);
    }
    struct pacha_message reply;
    ipc_message(&reply, &result, sizeof result);
    ipc_reply(box, &reply);
}

/* Supervisor は認証済みの資格情報を添付し、要求元は専用の受信端で待つ。 */
void deployment_submit(struct ipc_inbox *box)
{
    struct pacha_message request = box->delivery.message;
    if (request.size != sizeof(struct cap_command) || request.count != 3 ||
        request.rights[1] != PACHA_R_READ || request.rights[2] != PACHA_R_SEND) {
        return;
    }
    int completion = ipc_detach(box, 2);
    request.count = 2;
    struct cap_answer result = execute_plan(&request, 0, &completion);
    if (completion >= 0) {
        struct pacha_message reply;
        ipc_message(&reply, &result, sizeof result);
        ipc_send(completion, &reply);
        pacha_sys_fd_close(completion);
    }
}
