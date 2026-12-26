#include "local.h"

/* PCIDとGlobalなユーザーPTEは無効。CPU自身によるCR3離脱を応答とする。
 * activeは参加区間内で公開し、離脱時だけは排他の取得より前に消す。 */
static uint32_t draining_all;

bool space_available(const struct address_space *s)
{
    return !draining_all && !s->draining && !s->frozen;
}

bool space_admit(struct address_space *s)
{
    struct local *p = here();
    if (!space_available(s))
        return false;
    check(space_enter(s, p->cpu->id));
    __atomic_store_n(&p->active, s, __ATOMIC_RELEASE);
    return true;
}

void space_depart(struct address_space *s)
{
    struct local *p = here();
    check(space_leave(s, p->cpu->id, kernel_root));
    __atomic_store_n(&p->active, NULL, __ATOMIC_RELEASE);
}

static struct address_space *active(uint32_t cpu)
{
    return __atomic_load_n(&locals[cpu].active, __ATOMIC_ACQUIRE);
}

/* 編集区間を離れている間は空間の中身を読まない。aがNULLなら共有元の変更で、
 * 再参加を全体で止める。通常の変更は対象と出力先だけを止める。 */
static bool participating(uint32_t cpu, struct address_space *a, struct address_space *b)
{
    struct address_space *s = active(cpu);
    return s && (!a || s == a || s == b);
}

static int drain(struct address_space *a, struct address_space *b, struct shared_memory *memory)
{
    bool targets[MAX_CPUS] = {0};
    bool any = false;
    for (uint32_t i = 0; i < graph.count; ++i) {
        struct address_space *s = active(i);
        if (s && (!a || s == a || s == b) && (!memory || space_aliases(s, memory))) {
            targets[i] = true;
            any = true;
        }
    }
    if (!any)
        return OK;

    /* 対象Taskまたは共有元を保持して呼ぶ。複数の変更元が重なっても自分の
     * 再参加禁止だけを外す。IPIの到着ではなく旧CR3の離脱を応答とする。 */
    uint32_t *barrier = a ? &a->draining : &draining_all;
    ++*barrier;
    if (b)
        ++b->draining;
    edit_end(&graph);
    flush_kicks();
    here()->events |= SHOT_DOWN;
    for (uint32_t i = 0; i < graph.count; ++i)
        if (targets[i] && participating(i, a, b))
            send_ipi(i, IPI_TLB);
    /* 無応答のCPUを集合から外して進むと、返却済みフレームにアクセスできる。
     * 進行不能時は再利用を禁止したまま診断を残す。 */
    uint64_t until = now() + 3000000000;
    __asm__ volatile("sti" ::: "memory");
    for (uint32_t i = 0; i < graph.count; ++i)
        while (targets[i] && participating(i, a, b)) {
            if (now() >= until)
                user_stop(TIMEOUT);
            pause_cpu();
        }
    __asm__ volatile("cli" ::: "memory");
    edit_begin(&graph);
    --*barrier;
    if (b)
        --b->draining;
    /* 待機中に別のCPUが初めて共有ページを設置した場合、元の対象集合では
     * 不十分になり得る。変更に着手する前に再試行を返す。 */
    if (memory) {
        for (uint32_t i = 0; i < graph.count; ++i) {
            struct address_space *s = active(i);
            if (s && space_aliases(s, memory))
                return AGAIN;
        }
    }
    return OK;
}

void drain_space(struct address_space *s)
{
    check(drain(s, NULL, NULL));
}

int drain_call(struct sys_context *c, const struct pacha_regs *r)
{
    uint64_t group = r->rax, op = r->rdi;
    struct address_space *own = sys_space(c);
    const struct sys_spec *spec = sys_request(r);
    if (!spec)
        return OK;
    /* 出力固定でCOWが必要な場合も、古い変換を使えるCPUを先に退去させる。 */
    bool copy = space_replaces(own, r->r8, r->r9);
    bool alias = (group == PACHA_SYS_MEMORY &&
                  (op == PACHA_MEMORY_RESIZE || op == PACHA_MEMORY_DISCARD)) ||
                 (group == PACHA_SYS_PAGER &&
                  (op == PACHA_PAGER_SUPPLY || op == PACHA_PAGER_WRITEBACK_BEGIN ||
                   op == PACHA_PAGER_DETACH));
    bool mapping = group == PACHA_SYS_MEMORY && op >= PACHA_MEMORY_MAP &&
                   op <= PACHA_MEMORY_KEY && op != PACHA_MEMORY_QUERY;
    if (!mapping && !alias) {
        if (copy || group == PACHA_SYS_FUTEX || (group == PACHA_SYS_IO && op == PACHA_IO_READ) ||
            (group == PACHA_SYS_TASK && op == PACHA_TASK_CLONE))
            drain_space(own);
        return OK;
    }
    if (r->rsi > INT32_MAX)
        return BAD_FD;
    const struct capability *cap = sys_cap(c, r->rsi);
    if (!cap || cap->object->type != spec->target)
        return BAD_FD;
    if ((cap->rights & spec->rights) != spec->rights)
        return DENIED;
    /* 空間の所有Taskを保持する。待っている間にFDが閉じられた場合は、
     * 取り直した別の対象へ古い要求を適用しない。 */
    struct fd_key key = {sys_files(c), r->rsi, sys_files(c)->slots[r->rsi].generation};
    struct object *object = cap->object;
    int error = object_get(object);
    if (error)
        return error;
    struct address_space *s = mapping ? ((struct task *)object)->space : NULL;
    if (alias) {
        /* Pagerの貸出・書戻しでは追加の共有元がユーザー入力で決まる。
         * 単独のMemoryを変更する場合だけ別名のあるCPUにIPIを絞る。 */
        struct shared_memory *m = group == PACHA_SYS_MEMORY ? (struct shared_memory *)object : NULL;
        error = drain(NULL, NULL, m);
    } else if (s) {
        error = drain(s, copy && s != own ? own : NULL, NULL);
        /* 退去待ちの間に最後のThreadが終了した場合、ここで空間を回収可能にする。 */
        if (((struct task *)object)->state == EXITED) {
            c->runtime->collect = true;
            error = CLOSED;
        }
    } else {
        error = CLOSED;
    }
    if (!fd_current(key.table, key) ||
        (s != own && !copy && !alias && space_replaces(own, r->r8, r->r9)))
        error = AGAIN;
    sys_put(c->runtime, object);
    return error;
}
