#include "local.h"
#include "pci.h"

extern void user_result(uint64_t id, int result);
extern void smp_report(uint32_t index, uint32_t events);

/* 生存リストは割当側で更新する。空判定は最後の回収を行う編集側に限る。 */
static bool stopping;
static uint64_t retry_at;

static void check_shutdown(struct sys_runtime *rt)
{
    if (rt->live || stopping)
        return;
    stopping = true;
    for (uint32_t i = 0; i < graph.count; ++i)
        kick(&rt->scheduler->cpus[i]);
}

/* 失敗した停止処理の所有者はCPU 0。停止確認に応答しない装置があっても、
 * 編集区間を独占せずにタイマーで再検査し、他のTaskを実行できるようにする。 */
static void retry_dma(void)
{
    struct sys_runtime *rt = boot_runtime();
    if (!dma_pending(rt) || now() < retry_at)
        return;
    edit_begin(&graph);
    dma_service(rt);
    check_observers();
    retry_at = now() + 1000000;
    check_shutdown(rt);
    edit_end(&graph);
    flush_kicks();
}

static void arm(struct cpu *cpu)
{
    uint64_t deadline = sched_deadline(cpu, &cpu->deadlines);
    if (!cpu->id && dma_pending(boot_runtime()) && retry_at < deadline)
        deadline = retry_at;
    if (!cpu->id) {
        uint64_t output = console_deadline();
        if (output < deadline)
            deadline = output;
    }
    clock_arm(deadline);
}

static void finish_current(void)
{
    /* 終了は所属表と最後の参照を同時に変える。退避済みの実行者だけが
     * Taskから切り離せる。回収開始後はnもThreadも参照しない。 */
    edit_begin(&graph);
    struct cpu *cpu = here()->cpu;
    struct sys_node *n = current();
    if (!n->thread.exiting)
        check(thread_exit(&n->thread, FAULT));
    uint64_t id;
    check(sched_save(cpu, EXIT_THREAD, now(), true, &id));
    check(sched_saved(cpu, id));
    user_result(n->id, n->thread.result);
    struct sys_runtime *rt = boot_runtime();
    sys_collect(rt);
    check_observers();
    check_shutdown(rt);
    edit_end(&graph);
    flush_kicks();
}

static _Noreturn void shutdown(void)
{
    struct local *p = here();
    clock_arm(UINT64_MAX);
    __atomic_store_n(&p->stopped, true, __ATOMIC_RELEASE);
    if (p->cpu->id)
        for (;;)
            __asm__ volatile("cli; hlt");
    for (uint32_t i = 0; i < graph.count; ++i) {
        while (!__atomic_load_n(&locals[i].stopped, __ATOMIC_ACQUIRE))
            pause_cpu();
    }
    /* 最後のTaskが残したUART出力を、同期出力の終了報告が追い越さないようにする。
     * 送信不能でも停止を完了できるよう、排出時間には全体で上限を設ける。 */
    uint64_t start = now();
    while (console_deadline() != UINT64_MAX && now() - start < 200000000) {
        console_service();
        pause_cpu();
    }
    for (uint32_t i = 0; i < graph.count; ++i)
        smp_report(i, locals[i].events);
    struct factory *root = boot_factory();
    if (root->used.bytes || root->used.pages || root->pending.bytes || root->pending.pages ||
        root->delegated.bytes || root->delegated.pages)
        user_stop(BUSY);
    user_stop(OK);
}

/* 入口でレジスタとXStateは退避済み。ThreadとCPUの排他を維持したまま
 * 実行権を返して期限を登録し、Blockedが見えた時には解除も可能にする。 */
static void save(struct cpu *cpu, struct thread *th, enum save_reason reason)
{
    uint64_t token;
    check(sched_save(cpu, reason, now(), true, &token));
    check(sched_saved(cpu, token));
    if (th->state == BLOCKED && th->parked && th->wait.state == ARMED &&
        th->wait.deadline != UINT64_MAX) {
        struct execution *state = (struct execution *)node_of(th)->execution;
        check(timer_arm(&cpu->deadlines, &state->alarm, th));
    }
}

static bool steal(struct cpu *idle)
{
    struct scheduler *scheduler = boot_runtime()->scheduler;
    uint64_t tried[(MAX_CPUS + 63) / 64] = {0};
    struct affinity skip = {tried, (graph.count + 63) / 64};
    for (;;) {
        struct cpu *src = sched_donor(scheduler, idle, skip);
        if (!src)
            return false;
        tried[src->id / 64] |= UINT64_C(1) << (src->id % 64);
        /* 供給元の最後の一本を奪い合わない。負荷は候補を絞るためだけに使う。 */
        if (__atomic_load_n(&src->load_hint, __ATOMIC_RELAXED) < 2)
            continue;
        if (steal_ready(src, idle) == OK) {
            here()->events |= MIGRATED;
            return true;
        }
    }
}

static bool pick(struct cpu *cpu)
{
    int error = dispatch_ready(cpu, now());
    if (error == OK)
        return true;
    if (error != AGAIN)
        user_stop(error);
    if (steal(cpu))
        return false;
    struct lock_guard queue;
    guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
    bool empty = !cpu->head;
    if (empty)
        arm(cpu);
    guard_drop(&queue);
    leave();
    if (empty) {
        /* 最終検査後の遠隔投入には必ずIPIが伴う。IF=0のまま解放し、
         * 割込み許可と停止の隙間で通知を消費しない。 */
        __asm__ volatile("sti; hlt; cli" ::: "memory");
    }
    enter();
    return false;
}

_Noreturn void schedule(void)
{
    struct local *p = here();
    struct cpu *cpu = p->cpu;
    for (;;) {
        if (!cpu->id) {
            console_service();
            pci_service();
            retry_dma();
        }
        expire_deadlines();
        enter();
        if (stopping) {
            leave();
            shutdown();
        }
        if (!cpu->current && !pick(cpu)) {
            leave();
            continue;
        }
        struct sys_node *n = current();
        struct thread *th = &n->thread;
        struct execution *state = (struct execution *)n->execution;
        struct lock_guard thread, queue;
        guard_take(&thread, &th->run_lock, LOCK_THREAD, (uintptr_t)th);
        if (th->exiting || !valid_context(&n->context)) {
            guard_drop(&thread);
            leave();
            finish_current();
            continue;
        }
        /* 退避前に供給が済む場合もある。例外復帰ではRAXもRIPも変更せず、
         * 元の命令を再実行して現在の写像とアクセス権を再検査する。 */
        if (state->fault_access && th->wait.state == DONE) {
            int result;
            check(wait_take(th, th->wait.token, &result));
            state->fault_access = 0;
            if (result) {
                guard_drop(&thread);
                leave();
                if (!state->signals.settings.handler) {
                    finish_current();
                    continue;
                }
                /* 供給失敗も発端はユーザー命令の#PF。Pagerの返した値をCPUの
                 * エラーコードと混同せず、要求時の番地とアクセス種別を渡す。 */
                edit_begin(&graph);
                if (!th->exiting)
                    deliver_exception(14, state->address, state->fault_code);
                check_observers();
                edit_end(&graph);
                flush_kicks();
                continue;
            }
        }
        bool park = (state->call.pending || state->fault_access) && th->wait.state == ARMED;
        if (state->call.pending && !park && !thread_paused(th)) {
            guard_drop(&thread);
            leave();
            resume_call(&state->call);
            continue;
        }
        if (!state->fault_access && !thread_paused(th) && signal_ready(n)) {
            guard_drop(&thread);
            leave();
            deliver_signal();
            continue;
        }
        guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
        bool yield = state->yield;
        state->yield = false;
        if (park || yield || sched_due(cpu, now())) {
            enum save_reason reason = park ? PARK : thread_paused(th) ? STOP : yield ? YIELD : PREEMPT;
            if (reason == PREEMPT && p->timer_irq)
                p->events |= PREEMPTED;
            save(cpu, th, reason);
            guard_drop(&queue);
            guard_drop(&thread);
            leave();
            p->timer_irq = false;
            continue;
        }
        p->timer_irq = false;
        /* 新規参加を禁止した空間はカーネルCR3のまま再検査する。
         * 編集側が再取得できるよう、待つ前に参加を終了する。 */
        bool allowed = space_admit(th->task->space);
        if (allowed) {
            check(sched_account(cpu, now(), true));
            cpu->in_user = true;
            arm(cpu);
        }
        guard_drop(&queue);
        guard_drop(&thread);
        leave();
        if (allowed)
            return_to_user();
        pause_cpu();
    }
}
