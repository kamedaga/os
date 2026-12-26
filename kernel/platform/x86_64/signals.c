#include "local.h"

static struct signal_context *signals(struct thread *th)
{
    return &((struct execution *)node_of(th)->execution)->signals;
}

/* 送信時と登録直後の配送判定を揃える。保留対象の待機では配送を
 * 再試行せず、通常の完了処理がpendingを解いてから信号を取り出す。 */
static bool delivery_enabled(const struct sys_node *n)
{
    const struct execution *state = (const struct execution *)n->execution;
    const struct signal_context *s = &state->signals;
    if (!s->settings.handler || s->frame)
        return false;
    if (!state->call.pending)
        return true;
    switch (state->call.regs.rax) {
    case PACHA_SYS_IPC: return !(s->defer & PACHA_DEFER_IPC);
    case PACHA_SYS_WAIT: return !(s->defer & PACHA_DEFER_WAIT);
    default: return true;
    }
}

static bool accepts(struct thread *th, uint64_t number)
{
    return !th->exiting && number && delivery_enabled(node_of(th)) &&
           !(signals(th)->settings.mask & (UINT64_C(1) << (number - 1)));
}

static bool interrupt_wait(struct thread *th, uint64_t number)
{
    if (!accepts(th, number))
        return false;
    if (th->state == RUNNING)
        kick(th->cpu);
    /* Pagerの要求には独立した寿命がある。通常の待機だけを取消し、
     * 完了済みのIPCや期限の結果は上書きしない。 */
    if (th->wait.state == ARMED && node_of(th)->execution->pending)
        wait_complete(th, th->wait.token, CANCELLED);
    return th->state == RUNNING || th->state == READY;
}

static int64_t configure(struct sys_context *c)
{
    struct execution *state = (struct execution *)c;
    struct signal_context *s = &state->signals;
    struct pacha_signal_state a = c->in.signal_state;
    c->out.signal_state = s->settings;
    if (a.handler || !a.restore) {
        if (s->frame)
            return BUSY;
        s->settings = a;
        return OK;
    }

    struct pacha_signal_frame frame;
    if (a.restore != s->frame || user_read(sys_space(c), a.restore, &frame, sizeof frame) ||
        frame.generation != s->generation || !valid_context(&frame.context))
        return FAULT;
    /* 特権フラグの検査後に一度だけ消費する。XRSTORの入力をユーザーの
     * フレームに置くと未対応ビットでカーネル内に例外を起こせる。 */
    page_copy(state->xstate, s->saved, sizeof s->saved);
    state->domain = s->interrupted;
    current()->context = frame.context;
    s->frame = 0;
    return SYS_RESTORED;
}

int64_t signal_call(struct sys_context *c)
{
    if (c->regs.rax == PACHA_SYS_THREAD && c->regs.rdi == PACHA_THREAD_SIGNAL_STATE)
        return configure(c);
    struct pacha_signal a = c->in.signal;
    if (!a.number || a.number > 64)
        return INVALID;
    if (c->regs.rax == PACHA_SYS_TASK) {
        struct task *t = (struct task *)c->target;
        if (t->state != LIVE)
            return CLOSED;
        int error = signal_post(&t->pending, a.number, a.value);
        if (error)
            return error;
        /* 停止中も通常の待機は完了させる。実行権の再取得は再開操作まで
         * notify_threadが保留するため、無期限待機でも再開時に配送できる。 */
        struct thread *paused = NULL;
        for (struct thread *p = t->threads; p; p = p->next_member) {
            if (thread_paused(p)) {
                if (accepts(p, a.number) && node_of(p)->execution->pending)
                    paused = p;
            } else if (interrupt_wait(p, a.number)) {
                return OK;
            }
        }
        if (paused)
            interrupt_wait(paused, a.number);
    } else {
        struct thread *th = (struct thread *)c->target;
        if (th->exiting || th->state == DEAD)
            return CLOSED;
        int error = signal_post(&signals(th)->pending, a.number, a.value);
        if (error)
            return error;
        interrupt_wait(th, a.number);
    }
    return OK;
}

/* 個別宛てを先に処理し、同じ宛先では小さい番号から選ぶ。
 * Task宛ての保留ビットを落とすのは編集権を持つ配送側だけ。 */
static struct signal_queue *next_signal(struct sys_node *n, uint64_t *number)
{
    if (!delivery_enabled(n))
        return NULL;
    struct signal_context *s = signals(&n->thread);
    struct signal_queue *q = &s->pending;
    uint64_t ready = signal_visible(q, s->settings.mask);
    if (!ready) {
        q = &n->thread.task->pending;
        ready = signal_visible(q, s->settings.mask);
    }
    if (!ready)
        return NULL;
    *number = 1 + __builtin_ctzll(ready);
    return q;
}

bool signal_ready(struct sys_node *n)
{
    uint64_t number;
    return next_signal(n, &number) != NULL;
}

static bool install(struct sys_node *n, struct pacha_signal_frame *frame)
{
    struct execution *state = (struct execution *)n->execution;
    struct signal_context *s = &state->signals;
    if (!s->settings.handler || s->frame || generation_next(&s->generation))
        return false;
    /* 通常スタックのred zoneとハンドラの戻り番地を上書きしない。 */
    if (!s->settings.restore && n->context.rsp < 128)
        return false;
    uint64_t top = s->settings.restore ? s->settings.restore : n->context.rsp - 128;
    if (top < sizeof *frame + 24)
        return false;
    uint64_t address = (top - sizeof *frame) & ~UINT64_C(15);
    struct address_space *space = n->thread.task->space;
    if (space_replaces(space, address, sizeof *frame))
        drain_space(space);
    if (n->thread.exiting)
        return false;
    struct user_span span = {0};
    if (user_pin(space, address, sizeof *frame, true, &span))
        return false;
    frame->generation = s->generation;
    frame->context = n->context;
    user_write(&span, frame, sizeof *frame);
    user_unpin(&span);
    page_copy(s->saved, state->xstate, sizeof s->saved);
    /* 退避した実行モードはユーザーが書ける信号フレームから復元しない。 */
    s->interrupted = state->domain;
    state->domain = (struct domain){.pkru = state->domain.handler ?
                                    state->domain.caller_pkru : state->domain.pkru};
    s->frame = address;
    n->context.rip = s->settings.handler;
    n->context.rsp = address - 8;
    n->context.rflags = 0x202;
    n->context.rdi = address;
    return true;
}

void deliver_exception(unsigned vector, uint64_t address, uint64_t code)
{
    struct sys_node *n = current();
    struct pacha_signal_frame frame = {.vector = vector, .address = address, .error = code};
    if (!install(n, &frame) && !n->thread.exiting)
        task_exit(n->thread.task, FAULT);
}

void deliver_signal(void)
{
    edit_begin(&graph);
    struct sys_node *n = current();
    /* 参加区間から編集区間に移る間に別CPUがTask宛ての通知を取れる。
     * ここで一件だけ確保し、COW退避で排他を返す前に保留を解除する。 */
    if (!n->thread.exiting && !thread_paused(&n->thread)) {
        uint64_t number;
        struct signal_queue *q = next_signal(n, &number);
        if (q) {
            if (n->execution->pending) {
                /* 登録より先に届いた通知も、待機の後始末を済ませてから配送する。 */
                interrupt_wait(&n->thread, number);
            } else {
                struct pacha_signal_frame frame = {.signal.number = number};
                check(signal_remove(q, number, &frame.signal.value));
                if (!install(n, &frame) && !n->thread.exiting)
                    task_exit(n->thread.task, FAULT);
            }
        }
    }
    check_observers();
    edit_end(&graph);
    flush_kicks();
}
