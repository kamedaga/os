#include "entry_internal.h"
#include "parallel.h"

_Static_assert(sizeof(struct ipc_message) == sizeof(struct pacha_message) &&
               offsetof(struct ipc_message, rights) == offsetof(struct pacha_message, rights) &&
               sizeof(struct ipc_result) == sizeof(struct pacha_delivery) &&
               offsetof(struct ipc_result, reply_fd) == offsetof(struct pacha_delivery, reply),
               "Internal IPC layout does not match the public ABI");

static int64_t create_channel(struct sys_context *c, uint16_t type, bool pair)
{
    struct pacha_alloc a;
    if (type == OBJ_EVENT) {
        if (c->in.event_create.reserved)
            return INVALID;
        a = (struct pacha_alloc){c->in.event_create.create, c->in.event_create.initial};
    } else {
        a = c->in.alloc;
    }
    struct factory *f;
    int error = sys_factory(c, &a.create, type, &f);
    if (error)
        return error;
    uint16_t other = type == OBJ_PIPE_READ ? OBJ_PIPE_WRITE : type;
    if (pair && (c->in.pair_create.second_rights & ~fd_allowed(other)))
        return DENIED;
    if (type != OBJ_EVENT && a.amount > UINT32_MAX)
        return LIMIT;
    if (type == OBJ_TIMER && a.amount != PACHA_MONOTONIC &&
        (a.amount != PACHA_REALTIME || !c->runtime->epoch_ns))
        return a.amount == PACHA_REALTIME ? IO : INVALID;
    struct sys_node *n = sys_new(c->runtime, type);
    if (!n)
        return NO_MEMORY;
    struct fd_table *t = sys_files(c);
    uint32_t ids[2];
    switch (type) {
    case OBJ_PIPE_READ: error = io_pipe(sys_ram(c), f, t, a.amount, ids); break;
    case OBJ_EVENT:
        error = io_event(sys_ram(c), f, t, a.amount, c->in.event_create.mode, ids);
        break;
    case OBJ_TIMER: error = io_timer(sys_ram(c), f, t, &c->thread->cpu->deadlines, ids); break;
    default: error = ipc_open(sys_ram(c), f, t, a.amount, pair, ids); break;
    }
    if (error) {
        sys_free(c->runtime, n);
        return error;
    }
    /* 生成側の初期権限は表の排他を解く前に要求範囲へ絞る。 */
    for (unsigned i = 0; i < (pair ? 2u : 1u); ++i) {
        struct capability *cap = &t->slots[ids[i]].cap;
        cap->object->flags = SYS_MANAGED;
        cap->rights = i ? c->in.pair_create.second_rights : a.create.rights;
    }
    struct object *object = t->slots[ids[0]].cap.object;
    if (type == OBJ_ENDPOINT) {
        n->endpoint = (struct endpoint *)object;
        n->endpoint->node = n->endpoint->peer->node = n;
    } else {
        n->stream = ((struct io_port *)object)->stream;
        n->stream->node = n;
        if (type == OBJ_TIMER && a.amount == PACHA_REALTIME)
            n->stream->epoch_ns = c->runtime->epoch_ns;
    }
    if (!pair)
        return ids[0];
    c->out.pair = (struct pacha_pair){ids[0], ids[1]};
    return OK;
}

static int64_t transfer(struct sys_context *c, bool write)
{
    struct pacha_range ranges[PACHA_BATCH];
    /* レジスタの指す領域はリスト記述子だけ。配列と各要素も匿名・配置済み
     * であることを確認し、共有元やCOWに触れる前に編集側でやり直す。 */
    struct pacha_list list = c->in.list;
    if (list.count > PACHA_BATCH)
        return LIMIT;
    if (c->local && !space_local(sys_space(c), list.address, list.count * sizeof *ranges, false))
        return SYS_RELOCK;
    int error = sys_list(c, list, ranges, sizeof *ranges);
    if (error)
        return error;
    if (c->local)
        for (unsigned i = 0; i < list.count; ++i)
            if (!space_local(sys_space(c), ranges[i].address, ranges[i].bytes, !write))
                return SYS_RELOCK;
    /* 各ベクタの両端が別ページになっても、総量と端数の上限から枠数が決まる。 */
    enum { PARTS = PACHA_IO_BYTES / PAGE_SIZE + 2 * PACHA_BATCH };
    struct page_pin pins[PARTS] = {0};
    struct io_vec vec[PARTS];
    size_t used = 0, bytes = 0;
    unsigned count = 0;
    for (unsigned i = 0; i < c->in.list.count && !error; ++i) {
        uint64_t va = ranges[i].address, left = ranges[i].bytes;
        if (left > PACHA_IO_BYTES - used) {
            error = LIMIT;
            break;
        }
        if (left && (va >= USER_END || left > USER_END - va)) {
            error = FAULT;
            break;
        }
        used += left;
        while (left) {
            size_t offset = va % PAGE_SIZE, n = PAGE_SIZE - offset;
            if (n > left)
                n = left;
            uint64_t request;
            error = space_fault(sys_space(c), va, write ? VM_READ : VM_WRITE, &request);
            if (!error)
                error = space_pin(sys_space(c), va, !write, &pins[count]);
            if (error) {
                if (error != QUOTA && error != NO_MEMORY && error != AGAIN)
                    error = FAULT;
                break;
            }
            unsigned char *page = frame_data(sys_ram(c), pins[count].frame);
            vec[count++] = (struct io_vec){page + offset, n};
            va += n;
            left -= n;
        }
    }
    int64_t result = 0;
    if (!error && count) {
        /* 固定済みページと保持参照だけを使う。転送中に他のFDを利用できる
         * ようにし、固定数に触れる前には必ず同じTaskの排他を取り直す。 */
        struct task *t = c->thread->task;
        if (c->local)
            guard_drop(&c->access);
        if (c->target->type == OBJ_LOG) {
            c->vectors = vec;
            c->vector_count = count;
            result = sys_machine(c);
            c->vectors = NULL;
            c->vector_count = 0;
            if (result >= 0 && (uint64_t)result > used)
                result = IO;
        } else {
            error = io_transfer((struct io_port *)c->target, write, vec, count, &bytes);
        }
        if (c->local)
            guard_take(&c->access, &t->access, LOCK_FD, (uintptr_t)t);
    }
    while (count)
        if (page_unpin(sys_ram(c), &pins[--count]))
            __builtin_trap();
    if (error)
        return error;
    return c->target->type == OBJ_LOG ? result : (int64_t)bytes;
}

static int64_t ipc_op(struct sys_context *c)
{
    uint64_t op = c->regs.rdi;
    struct endpoint *e = (struct endpoint *)c->target;
    struct fd_table *files = sys_files(c);
    /* 通知ビットの送受信にはメッセージ本体も返信枠もない。 */
    if (op == PACHA_IPC_NOTIFY)
        return ipc_notify(e, c->in.value.value);
    if (op == PACHA_IPC_TAKE) {
        struct ipc_wait wait = {c->thread, c->in.take.deadline, c->now};
        int result = ipc_take(e, c->in.take.mask, &c->out.value.value, &wait);
        return result == IPC_WAITING ? sys_pending(c) : result;
    }
    struct ipc_message m;
    page_copy(&m, &c->in.message, sizeof m);
    struct pacha_receive a = c->in.call.receive;
    if (op == PACHA_IPC_RECEIVE)
        a = c->in.receive;
    struct ipc_capacity cap = {a.bytes, a.fds};
    if ((op == PACHA_IPC_RECEIVE || op == PACHA_IPC_CALL || op == PACHA_IPC_REPLY_RECEIVE) &&
        (cap.bytes > IPC_BYTES || cap.fds > IPC_FDS))
        return LIMIT;
    int error;
    struct ipc_wait wait = {c->thread, a.deadline, c->now};
    switch (op) {
    case PACHA_IPC_ENDPOINT: case PACHA_IPC_PAIR:
        return create_channel(c, OBJ_ENDPOINT, op == PACHA_IPC_PAIR);
    case PACHA_IPC_SEND: return ipc_send(e, files, &m);
    case PACHA_IPC_REPLY:
        /* 入口が返信枠を保持している。FD 消費後の最終返却は release が行う。 */
        return ipc_reply(files, c->regs.rsi, &m);
    case PACHA_IPC_CALL:
        error = ipc_call(e, c->thread, &m, cap, &c->delivery, a.deadline, c->now);
        return error ? error : sys_pending(c);
    case PACHA_IPC_REPLY_RECEIVE:
        if (c->in.reply_receive.reserved || c->in.reply_receive.reply < 0)
            return INVALID;
        error = ipc_reply_receive(e, files, c->in.reply_receive.reply, &m, cap, &c->delivery, &wait);
        c->progress = c->delivery.flags;
        /* 返信は確定した。再開後は受信だけを行い、返信FDを再解釈しない。 */
        if (c->progress & IPC_REPLIED) {
            if (!c->local)
                c->runtime->collect = true;
            c->regs.rdi = PACHA_IPC_RECEIVE;
            c->in.receive = a;
        }
        break;
    case PACHA_IPC_RECEIVE:
        error = ipc_receive(e, files, cap, &c->delivery, &wait);
        break;
    default: return INVALID;
    }
    if (error == IPC_WAITING)
        return sys_pending(c);
    if (!error) {
        page_copy(&c->out.delivery, &c->delivery, sizeof c->delivery);
        c->out.delivery.flags |= c->progress;
    }
    return error;
}

static int64_t key(struct sys_context *c, uint64_t address, struct futex **out)
{
    if (address % 4)
        return INVALID;
    if (c->local && !space_local(sys_space(c), address, sizeof(uint32_t), true))
        return SYS_RELOCK;
    struct sys_runtime *rt = c->runtime;
    uint64_t request;
    int error = space_fault(sys_space(c), address, VM_WRITE, &request);
    if (error)
        return error == DENIED || error == INVALID ? FAULT : error;
    struct page_pin pin = {0};
    error = space_pin(sys_space(c), address, true, &pin);
    if (error)
        return error;
    unsigned char *base = frame_data(sys_ram(c), pin.frame);
    uint32_t *word = (uint32_t *)(base + address % PAGE_SIZE);
    /* 参加中はキー一覧の追加・削除がなく、このTaskの排他が写像を保つ。
     * キーがないWAKEと値が違うWAITには、割当も編集権も要らない。 */
    page_unpin(sys_ram(c), &pin);
    for (struct futex *k = rt->futexes.keys; k; k = k->next) {
        if (k->word != word)
            continue;
        if (c->local)
            return SYS_RELOCK;
        *out = k;
        return OK;
    }
    if (c->regs.rdi == PACHA_FUTEX_WAKE) {
        *out = NULL;
        return OK;
    }
    if (c->regs.rdi == PACHA_FUTEX_WAIT && !futex_matches(word, c->in.futex_wait.expected))
        return AGAIN;
    if (c->local)
        return SYS_RELOCK;
    struct sys_node *n = sys_new(rt, 0);
    if (!n)
        return NO_MEMORY;
    error = futex_bind(&rt->futexes, &n->futex, sys_space(c), address);
    if (error)
        sys_free(rt, n);
    else
        *out = &n->futex;
    return error;
}

/* WAIT/WAKE は編集区間で一つのキーだけを変更する。通知元の排他を
 * 解いた後も、待機者または PI 所有者がいれば unbind は撤去を拒む。
 * 完了済みの待機が参照するのはキーではなく領域の source。 */
static void reap_key(struct sys_runtime *rt, struct futex *key)
{
    /* 最後の固定解除でマッピングを失ったページの課金が戻ると、
     * 委譲元の Factory まで回収可能になるので連鎖の検査を残す。 */
    bool unmapped = !key->pin.frame->refs;
    if (futex_unbind(key) != OK)
        return;
    sys_free(rt, (struct sys_node *)((unsigned char *)key - offsetof(struct sys_node, futex)));
    if (unmapped)
        rt->collect = true;
}

void sys_reap_idle_futexes(struct sys_runtime *rt)
{
    /* 編集区間でのみ走査する。REQUEUE や別の起床で待機時の番地も
     * キーも無効になり得るので、現在の領域に残ったキーから探す。 */
    for (struct futex *f = rt->futexes.keys, *next; f; f = next) {
        next = f->next;
        if (!f->waiters.first && !f->owner)
            reap_key(rt, f);
    }
}

static int64_t futex_op(struct sys_context *c)
{
    union sys_record *a = &c->in;
    struct futex *x, *y;
    uint32_t n = 0;
    if ((c->regs.rdi == PACHA_FUTEX_WAIT && a->futex_wait.reserved) ||
        (c->regs.rdi == PACHA_FUTEX_WAKE && a->wake.reserved))
        return INVALID;
    int64_t error = key(c, a->value.value, &x);
    if (error)
        return error;
    /* 複数キーの操作や所有権の変更では、途中の失敗も含め従来の回収を行う。 */
    if (c->regs.rdi != PACHA_FUTEX_WAIT && c->regs.rdi != PACHA_FUTEX_WAKE)
        c->runtime->collect = true;
    switch (c->regs.rdi) {
    case PACHA_FUTEX_WAIT:
        error = futex_wait(x, c->thread, a->futex_wait.expected, a->futex_wait.deadline, c->now);
        if (error)
            reap_key(c->runtime, x);
        break;
    case PACHA_FUTEX_WAKE:
        if (!x)
            return 0;
        error = futex_wake(x, a->wake.limit, &n);
        reap_key(c->runtime, x);
        break;
    case PACHA_FUTEX_EXCHANGE: {
        struct pacha_exchange v = a->exchange;
        if (v.wake.reserved || v.wait.reserved)
            return INVALID;
        error = key(c, v.wait.address, &y);
        if (!error)
            error = futex_exchange(x, y, v.wake.limit, &n, c->thread, v.wait.expected,
                                   v.wait.deadline, c->now);
        c->out.value.value = n;
        n = 0;
        break;
    }
    case PACHA_FUTEX_REQUEUE: {
        struct pacha_requeue r = a->requeue;
        if (r.reserved)
            return INVALID;
        error = key(c, r.to, &y);
        if (!error)
            error = futex_requeue(x, y, r.expected, r.wake, r.move, &n);
        break;
    }
    case PACHA_FUTEX_UPDATE:
        if (a->update.reserved)
            return INVALID;
        error = futex_update(x, a->update.expected, a->update.value, a->update.limit, &n);
        break;
    case PACHA_FUTEX_PI:
        if (a->pi.release > 1 || !a->pi.owner || a->pi.owner != c->thread_id)
            return INVALID;
        error = a->pi.release ? futex_pi_unlock(x, c->thread) :
            futex_pi_lock(x, c->thread, a->pi.owner, a->pi.deadline, c->now);
        break;
    default: return INVALID;
    }
    if (error)
        return error;
    return c->thread->wait.state == ARMED ? sys_pending(c) : n;
}

static int cpu_time(struct sys_context *c, bool whole)
{
    struct task *t = c->thread->task;
    uint64_t total = 0;
    if (whole) {
        if (t->time_saturated || t->user_ns > UINT64_MAX - t->kernel_ns)
            return LIMIT;
        total = t->user_ns + t->kernel_ns;
    }
    for (struct thread *p = whole ? t->threads : c->thread; p; p = whole ? p->next_member : NULL) {
        if (p->user_ns > UINT64_MAX - total || p->kernel_ns > UINT64_MAX - total - p->user_ns)
            return LIMIT;
        total += p->user_ns + p->kernel_ns;
        /* 割込み前までの区間はIRQ入口ですでに計上されている。 */
        if (p->state == RUNNING && !p->cpu->irq_depth) {
            if (c->now < p->cpu->since)
                return AGAIN;
            uint64_t elapsed = c->now - p->cpu->since;
            if (elapsed > UINT64_MAX - total)
                return LIMIT;
            total += elapsed;
        }
    }
    c->out.time = (struct pacha_time){total, 1};
    return OK;
}

static int64_t time_op(struct sys_context *c)
{
    struct io_port *port = (struct io_port *)c->target;
    struct timer_setting old, setting = {c->in.timer.first, c->in.timer.period};
    switch (c->regs.rdi) {
    case PACHA_TIME_READ:
        if (c->in.value.value == PACHA_MONOTONIC) {
            c->out.time = (struct pacha_time){c->now, 1};
            return OK;
        }
        if (c->in.value.value == PACHA_THREAD_CLOCK || c->in.value.value == PACHA_TASK_CLOCK)
            return cpu_time(c, c->in.value.value == PACHA_TASK_CLOCK);
        if (c->in.value.value > PACHA_TASK_CLOCK)
            return INVALID;
        return sys_machine(c);
    case PACHA_TIME_TIMER: return create_channel(c, OBJ_TIMER, false);
    case PACHA_TIME_ARM: case PACHA_TIME_QUERY: {
        /* 期限列は単調時刻に統一する。過去の絶対期限を解除用の0と区別する。 */
        uint64_t epoch = port->stream->epoch_ns;
        if (setting.first && epoch)
            setting.first = setting.first > epoch ? setting.first - epoch : 1;
        int error = io_arm(port, c->regs.rdi == PACHA_TIME_ARM ? &setting : NULL, &old);
        if (!error && old.first)
            old.first += epoch;
        if (!error)
            c->out.timer = (struct pacha_timer){old.first, old.period};
        return error;
    }
    default: return sys_machine(c);
    }
}

int64_t sys_channels(struct sys_context *c)
{
    switch (c->regs.rax) {
    case PACHA_SYS_IPC: {
        uint64_t op = c->regs.rdi;
        if (!c->local || (op != PACHA_IPC_SEND && op != PACHA_IPC_CALL &&
                          op != PACHA_IPC_NOTIFY && op != PACHA_IPC_TAKE))
            return ipc_op(c);
        /* 端点は保持済み、入力はコピー済み、出力は固定済み。転送も返信FDの
         * 発行・消費もないので、別の端点を使う同一TaskのThreadを待たせない。
         * この間にFD番号が再利用されても、配送先は保持した参照から変わらない。 */
        struct task *task = c->thread->task;
        guard_drop(&c->access);
        int64_t result = ipc_op(c);
        guard_take(&c->access, &task->access, LOCK_FD, (uintptr_t)task);
        return result;
    }
    case PACHA_SYS_TIME: return time_op(c);
    case PACHA_SYS_FUTEX: return futex_op(c);
    default:
        if (c->regs.rdi == PACHA_IO_PIPE)
            return create_channel(c, OBJ_PIPE_READ, true);
        if (c->regs.rdi == PACHA_IO_EVENT)
            return create_channel(c, OBJ_EVENT, false);
        return transfer(c, c->regs.rdi == PACHA_IO_WRITE);
    }
}
