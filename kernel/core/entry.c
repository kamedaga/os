#include "entry_internal.h"
#include "parallel.h"

enum { OBJ_NONE = 0, OBJ_ANY = 254, OBJ_STREAM = 255, PACHA_R_NONE = 0,
       PACHA_SIZE_none = 0, PACHA_SIZE_bytes = 1 };

/*@ assigns \nothing;
    ensures \result == -1 <==> (group > 255 || op > 255);
    ensures \result >= 0 ==> \result / 256 == group && \result % 256 == op;
*/
static int operation_key(uint64_t group, uint64_t op)
{
    if (group > UINT8_MAX || op > UINT8_MAX)
        return -1;
    return (int)(group * 256 + op);
}

/* 番号を縮める前に上位ビットを検査する。巨大な番号で既知操作に別名を作らせない。 */
const struct sys_spec *sys_spec(uint64_t group, uint64_t op)
{
    switch (operation_key(group, op)) {
#define PACHA_GROUP(group, n)
#define PACHA_OP(group, name, n, type, right, in, out) \
    case PACHA_SYS_##group * 256 + n: { \
        _Static_assert(PACHA_SYS_##group != PACHA_SYS_WAIT || n != PACHA_WAIT_ONCE || !PACHA_SIZE_##out, \
                       "wait.once shares storage with the output pins"); \
        static const struct sys_spec spec = { PACHA_SIZE_##in, PACHA_SIZE_##out, \
                                              OBJ_##type, PACHA_R_##right }; \
        return &spec; \
    }
#include "../../abi/include/pacha/calls.def"
#undef PACHA_OP
#undef PACHA_GROUP
    default: return NULL;
    }
}

const struct capability *sys_cap(struct sys_context *c, int32_t number)
{
    struct fd_table *t = sys_files(c);
    if (number < 0 || (uint32_t)number >= t->count || !t->slots[number].cap.object)
        return NULL;
    return &t->slots[number].cap;
}

static int acquire(struct sys_context *c, const struct sys_spec *s)
{
    uint64_t fd = c->regs.rsi;
    if (!s->target)
        return fd == UINT64_MAX ? OK : INVALID;
    if (fd > INT32_MAX)
        return INVALID;
    const struct capability *cap = sys_cap(c, fd);
    if (!cap)
        return BAD_FD;
    uint16_t type = cap->object->type;
    if (s->target == OBJ_STREAM) {
        if (type != OBJ_PIPE_READ && type != OBJ_PIPE_WRITE && type != OBJ_EVENT &&
            type != OBJ_TIMER && type != OBJ_LOG)
            return BAD_FD;
    } else if (s->target != OBJ_ANY && s->target != type) {
        return BAD_FD;
    }
    return fd_acquire(sys_files(c), fd, type, s->rights, &c->target);
}

int sys_factory(struct sys_context *c, const struct pacha_create *a, uint16_t type,
                struct factory **out)
{
    if (a->reserved || a->factory < -1)
        return INVALID;
    if (a->rights & ~fd_allowed(type))
        return DENIED;
    if (a->factory == -1)
        *out = c->thread->task->object.owner;
    else {
        const struct capability *cap = sys_cap(c, a->factory);
        if (!cap || cap->object->type != OBJ_FACTORY)
            return BAD_FD;
        if (!(cap->rights & R_USE))
            return DENIED;
        *out = (struct factory *)cap->object;
    }
    return (*out)->state == ACTIVE ? OK : CLOSED;
}

int sys_list(struct sys_context *c, struct pacha_list list, void *dest, size_t stride)
{
    if (!list.count)
        return list.address ? INVALID : OK;
    if (list.count > PACHA_BATCH || stride > PACHA_IO_BYTES / list.count)
        return LIMIT;
    if (list.address % 8)
        return INVALID;
    return user_read(sys_space(c), list.address, dest, list.count * stride);
}

static int prepare(struct sys_context *c, const struct sys_spec *s, bool words)
{
    struct pacha_regs *r = &c->regs;
    if (words) {
        c->in.message.size = 16;
        page_copy(c->in.message.data, &r->rdx, 8);
        page_copy(c->in.message.data + 8, &r->r10, 8);
    } else if (s->input) {
        int error = user_read(sys_space(c), r->rdx, &c->in, s->input);
        if (error)
            return error;
    }
    if (!s->output)
        return OK;
    uint64_t bytes = s->output;
    if (r->rax == PACHA_SYS_WAIT && r->rdi == PACHA_WAIT_NEXT) {
        if (!r->r9 || r->r9 % bytes)
            return INVALID;
        if (r->r9 / bytes > PACHA_BATCH)
            return LIMIT;
        bytes = r->r9;
    }
    if (r->rax == PACHA_SYS_MEMORY && r->rdi == PACHA_MEMORY_MAP) {
        if (!c->in.list.count || c->in.list.count > PACHA_BATCH)
            return c->in.list.count ? LIMIT : INVALID;
        bytes *= c->in.list.count;
    }
    if (r->rax == PACHA_SYS_THREAD && r->rdi == PACHA_THREAD_SCHED_GET) {
        struct thread *th = (struct thread *)c->target;
        if (th->allowed.count > PACHA_BATCH)
            return LIMIT;
        bytes += th->allowed.count * sizeof(uint64_t);
    }
    if (s->output == PACHA_SIZE_bytes) {
        bytes = r->rdi == PACHA_SYSTEM_RANDOM ? c->in.value.value : c->in.log_read.capacity;
        if (!bytes || bytes > PACHA_IO_BYTES)
            return bytes ? LIMIT : INVALID;
    } else if (r->r8 % 8)
        return INVALID;
    if (r->r9 < bytes)
        return LIMIT;
    if (r->r8 >= USER_END || r->r9 > USER_END - r->r8)
        return FAULT;
    c->written = bytes;
    return user_pin(sys_space(c), r->r8, bytes, true, &c->output);
}

static int system_usage(struct sys_context *c)
{
    struct scheduler *s = c->runtime->scheduler;
    uint64_t index = c->in.value.value;
    if (index >= s->count)
        return INVALID;
    /* 割当ロックまたは編集権の下で読む。回復に必要な予約分は含めない。 */
    uint64_t pages = 0;
    for (struct buddy *b = sys_ram(c); b; b = b->next)
        pages += b->available[0];

    /* 他 CPU の区間を閉じると量子や課金を変えてしまう。キューの排他中に
     * 未精算分をコピーにだけ足す。相手が入口の時刻を追い越した場合は
     * 相手が精算済みの値を使い、差のアンダーフローを防ぐ。 */
    struct cpu *cpu = &s->cpus[index];
    struct lock_guard lock;
    guard_take(&lock, &cpu->queue_lock, LOCK_CPU, cpu->id);
    struct pacha_system_usage u = {cpu->user_ns, cpu->kernel_ns, cpu->idle_ns, cpu->irq_ns, pages};
    uint64_t start = cpu->irq_depth ? cpu->irq_start : cpu->since;
    uint64_t delta = c->now > start ? c->now - start : 0;
    if (cpu->irq_depth)
        u.irq_ns += delta;
    else if (!cpu->current || cpu->current->state != RUNNING)
        u.idle_ns += delta;
    else if (cpu->in_user)
        u.user_ns += delta;
    else
        u.kernel_ns += delta;
    guard_drop(&lock);
    c->out.system_usage = u;
    return OK;
}

static int64_t invoke(struct sys_context *c)
{
    switch (c->regs.rax) {
    case PACHA_SYS_FACTORY: case PACHA_SYS_FD:
        return sys_resources(c);
    case PACHA_SYS_JOB: return sys_job(c);
    case PACHA_SYS_TASK: case PACHA_SYS_THREAD:
        return sys_execution(c);
    case PACHA_SYS_WAIT:
        return sys_watch(c);
    case PACHA_SYS_IO: case PACHA_SYS_IPC: case PACHA_SYS_FUTEX: case PACHA_SYS_TIME:
        return sys_channels(c);
    case PACHA_SYS_MEMORY: case PACHA_SYS_PAGER:
        return sys_vm(c);
    case PACHA_SYS_SYSTEM:
        if (c->regs.rdi == PACHA_SYSTEM_USAGE)
            return system_usage(c);
        if (c->regs.rdi == PACHA_SYSTEM_INFO) {
            c->out.system_info = (struct pacha_system_info){
                c->runtime->scheduler->count, buddy_pages(sys_ram(c)), PAGE_SIZE };
            return OK;
        }
        return sys_machine(c);
    case PACHA_SYS_DEVICE:
        return sys_machine(c);
    default: return INVALID;
    }
}

int64_t sys_pending(struct sys_context *c)
{
    c->pending = true;
    c->token = c->thread->wait.token;
    return SYS_PENDING;
}

static void release(struct sys_context *c)
{
    if (c->once_table)
        watch_once_detach(c);
    if (c->poll_table) {
        --c->poll_table->watch_count;
        c->poll_table = NULL;
    }
    /* wait.once の監視番号と世代を次の呼出しの固定記録として読まない。 */
    if (c->regs.rax == PACHA_SYS_WAIT && c->regs.rdi == PACHA_WAIT_ONCE)
        c->output = (struct user_span){0};
    else
        user_unpin(&c->output);
    if (c->local) {
        /* 返信枠は最後のput直後に再利用される。以後ポインタを辿らない。
         * 終了済み端点の回収だけを参加区間の外で行う。 */
        if (c->target)
            sys_defer(c, c->target);
        if (object_put(&c->thread->object))
            __builtin_trap();
        c->target = NULL;
        c->pending = false;
        return;
    }
    if (c->target)
        sys_put(c->runtime, c->target);
    c->target = NULL;
    sys_put(c->runtime, &c->thread->object);
    c->pending = false;
    if (c->runtime->collect)
        sys_collect(c->runtime);
}

static int64_t finish(struct sys_context *c, int64_t result)
{
    if (result == SYS_PENDING)
        return result;
    if (c->regs.rax == PACHA_SYS_IPC && c->output.count &&
        (c->regs.rdi == PACHA_IPC_CALL || c->regs.rdi == PACHA_IPC_REPLY_RECEIVE || c->progress)) {
        /* 期限や受信失敗でも、既に確定した要求・返信を再送させない。 */
        c->out.delivery.flags = c->progress | c->delivery.flags;
        if (result < 0)
            user_write(&c->output, &c->out.delivery.flags, sizeof(uint64_t));
    }
    if ((result >= 0 || (result == TIMEOUT && c->regs.rax == PACHA_SYS_FUTEX &&
                         c->regs.rdi == PACHA_FUTEX_EXCHANGE)) && c->written) {
        if (c->written > sizeof c->out)
            __builtin_trap();
        if (c->regs.rax == PACHA_SYS_IPC && c->written == sizeof c->out.delivery)
            c->out.delivery.reserved = 0;
        user_write(&c->output, &c->out, c->written);
    }
    release(c);
    return result;
}

static bool observed_endpoint(const struct sys_context *c)
{
    if (!c->target || c->target->type != OBJ_ENDPOINT)
        return false;
    const struct endpoint *e = (const struct endpoint *)c->target;
    return e->observers || e->peer->observers;
}

static bool local_arguments(struct sys_context *c)
{
    uint64_t op = c->regs.rdi;
    switch (c->regs.rax) {
    case PACHA_SYS_IO:
        /* 監視中のストリームだけは編集側で条件を再検査する。ログは専用の排他を持つ。 */
        return !c->target || c->target->type == OBJ_LOG ||
               !((struct io_port *)c->target)->stream->observers;
    case PACHA_SYS_MEMORY:
        /* 自分の空間の木は既にTaskの排他内にある。他のTaskを照会するときは
         * 順序の異なる二つ目の排他を取らず、編集区間で対象を引き直す。 */
        return op != PACHA_MEMORY_QUERY || c->target == &c->thread->task->object;
    case PACHA_SYS_TIME:
        return op != PACHA_TIME_READ || c->in.value.value == PACHA_MONOTONIC ||
               c->in.value.value == PACHA_REALTIME || c->in.value.value == PACHA_THREAD_CLOCK;
    case PACHA_SYS_FD:
        if (op != PACHA_FD_CLOSE && op != PACHA_FD_DUP)
            return true;
        /* 他のTask・Thread・Factoryの所有権や購読に作用する操作は編集側へ渡す。 */
        if (op == PACHA_FD_CLOSE && (sys_files(c)->subscriptions || sys_files(c)->watch_count))
            return false;
        return (c->target->flags & SYS_MANAGED) &&
               (c->target->type == OBJ_ENDPOINT || c->target->type == OBJ_MEMORY ||
                (c->target->type >= OBJ_PIPE_READ && c->target->type <= OBJ_TIMER));
    case PACHA_SYS_IPC: {
        if (observed_endpoint(c))
            return false;
        const struct capability *reply = op == PACHA_IPC_REPLY_RECEIVE ?
            sys_cap(c, c->in.reply_receive.reply) : NULL;
        /* 他のFD表やFactoryに触れる可能性があれば配送前に解放して取り直す。
         * 返信先の予約数は返信枠の寿命中不変。callerは端点排他外では読まない。 */
        if (op == PACHA_IPC_SEND || op == PACHA_IPC_CALL || op == PACHA_IPC_REPLY ||
            op == PACHA_IPC_REPLY_RECEIVE) {
            if (c->in.message.count || (op == PACHA_IPC_CALL && c->in.call.receive.fds))
                return false;
        }
        const struct object *slot = op == PACHA_IPC_REPLY ? c->target : reply ? reply->object : NULL;
        return !slot || slot->type != OBJ_REPLY || !((const struct reply_slot *)slot)->reserved_fds;
    }
    default:
        return true;
    }
}

/* 実行前のTLB退避と本処理で同じ形式検査を使う。不正な要求で対象を保持したり、
 * 関係のないCPUをユーザー空間から退去させたりしない。 */
const struct sys_spec *sys_request(const struct pacha_regs *r)
{
    bool words = (r->rdi & PACHA_INLINE) != 0;
    uint64_t op = r->rdi & ~PACHA_INLINE;
    const struct sys_spec *s = sys_spec(r->rax, op);
    if (!s || (!s->output && (r->r8 || r->r9)))
        return NULL;
    if (words)
        return r->rax == PACHA_SYS_IPC && (op == PACHA_IPC_SEND || op == PACHA_IPC_REPLY) ? s : NULL;
    return r->r10 == s->input && (s->input || !r->rdx) && r->rdx % 8 == 0 ? s : NULL;
}

int64_t sys_dispatch(struct sys_context *c, const struct pacha_regs *regs)
{
    if (c->pending || c->thread->state != RUNNING || c->thread->exiting ||
        c->thread->wait.state != IDLE)
        return BUSY;
    c->regs = *regs;
    bool words = (c->regs.rdi & PACHA_INLINE) != 0;
    c->regs.rdi &= ~PACHA_INLINE;
    const struct sys_spec *s = sys_request(regs);
    if (!s)
        return INVALID;
    c->in = (union sys_record){0};
    c->out = (union sys_record){0};
    c->delivery = (struct ipc_result){0};
    c->progress = c->written = 0;
    /* 終了要求でTaskから切り離されても、保留中の出力と待機記録を片付けるまで
     * 呼出元のThreadを再利用させない。 */
    int error = object_get(&c->thread->object);
    if (error)
        return error;
    error = acquire(c, s);
    if (!error)
        error = prepare(c, s, words);
    if (error) {
        release(c);
        return error;
    }
    if (c->local && !local_arguments(c)) {
        release(c);
        return SYS_RELOCK;
    }
    return finish(c, invoke(c));
}

static void collect_after_wait(struct sys_context *c, int result)
{
    uint64_t group = c->regs.rax, op = c->regs.rdi;
    if (group == PACHA_SYS_FUTEX && op == PACHA_FUTEX_WAIT) {
        /* 起床側がいない期限切れ・取消だけ、残ったキーを探す。 */
        if (result != OK)
            sys_reap_idle_futexes(c->runtime);
        return;
    }
    /* IPC の端点と Pager は release まで保持する。対の端点も片側が
     * 生きていれば解放されない。未配送の転送権は別途 sys_drop で返す。 */
    if (group == PACHA_SYS_IPC || (group == PACHA_SYS_PAGER && op == PACHA_PAGER_RECEIVE))
        return;
    /* 一時監視のリンクは FD の失効時に外れる。単一端点を直接待つ場合だけは
     * 失効後も source.attached が最後の保持になり得る。 */
    if (group == PACHA_SYS_WAIT && op == PACHA_WAIT_ONCE && c->once_table)
        return;
    c->runtime->collect = true;
}

int64_t sys_resume(struct sys_context *c)
{
    if (!c->pending || c->thread->wait.token != c->token)
        return CLOSED;
    /* 受信待ちの間に別Threadが監視を始められる。完了を消費する前に戻す。 */
    /* 監視FDが消えた後はsource_finishが最後の保持を解く可能性がある。
     * 番号が再利用されていても編集側で回収まで進める。 */
    if (c->local && c->poll_table && !fd_current(c->poll_table, c->keys[0]))
        return SYS_RELOCK;
    if (c->local && observed_endpoint(c))
        return SYS_RELOCK;
    if (c->thread->exiting) {
        sys_abort(c);
        return SYS_EXITED;
    }
    if (c->thread->wait.state == ARMED) {
        if (!c->poll_table && (c->regs.rax == PACHA_SYS_WAIT || c->regs.rax == PACHA_SYS_PAGER))
            sys_recheck(c);
        wait_expire(c->thread, c->token, c->now);
    }
    int result;
    if (wait_take(c->thread, c->token, &result))
        return SYS_PENDING;
    c->pending = false;
    if (!c->local)
        collect_after_wait(c, result);
    if (c->regs.rax == PACHA_SYS_WAIT) {
        if (c->regs.rdi == PACHA_WAIT_SLEEP && result == TIMEOUT)
            result = OK;
        /* 起床後に別の受信者が先に取り出した場合も元の期限で待ち直す。 */
        if (c->regs.rdi == PACHA_WAIT_NEXT && result == OK)
            return finish(c, subscription_call(c));
        return finish(c, result);
    }
    if (c->regs.rax == PACHA_SYS_IPC && c->regs.rdi == PACHA_IPC_CALL) {
        struct capability cap;
        while (ipc_discard(c->thread, &cap))
            sys_drop(c->runtime, &cap);
        if (!result)
            page_copy(&c->out.delivery, &c->delivery, sizeof c->delivery);
    } else if (!result && c->regs.rax == PACHA_SYS_IPC)
        return finish(c, invoke(c));
    return finish(c, result);
}

void sys_abort(struct sys_context *c)
{
    if (!c->pending)
        return;
    struct thread *th = c->thread;
    c->local = false;
    wait_complete(th, c->token, CANCELLED);
    int ignored;
    if (th->state == RUNNING)
        wait_take(th, c->token, &ignored);
    if (c->regs.rax == PACHA_SYS_WAIT && c->regs.rdi == PACHA_WAIT_NEXT)
        subscription_abort(c);
    struct capability cap;
    while (ipc_discard(th, &cap))
        sys_drop(c->runtime, &cap);
    c->runtime->collect = true;
    release(c);
}
