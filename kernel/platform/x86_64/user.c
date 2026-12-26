#include "local.h"
#include "pci.h"
#include "vm_internal.h"

extern void user_bases(uint64_t *, bool);
extern _Noreturn void syscall_return(const struct pacha_context *);
extern _Noreturn void user_return(const struct pacha_context *);
extern void user_fault(uint64_t id, uint64_t vector, uint64_t code, uint64_t ip, uint64_t address);

_Static_assert(offsetof(struct pacha_context, rax) == 40 &&
               offsetof(struct pacha_context, rdi) == 72 &&
               offsetof(struct pacha_context, r15) == 152 &&
               sizeof(struct pacha_context) == 160, "Unexpected syscall frame");

static uint32_t xmask;
uint64_t kernel_root;

static void xstate(struct execution *state, bool save)
{
    unsigned char *area = state->xstate;
    if (!state->initialized) {
        /* 初回はゼロ初期化された領域を使い、ファームウェアや前のThreadの
         * SIMDレジスタを継承しない。FXRSTORにも正しい初期制御語を渡す。 */
        area[0] = 0x7f;
        area[1] = 3;
        area[24] = 0x80;
        area[25] = 0x1f;
        state->initialized = true;
    }
    if (xmask) {
        if (save)
            __asm__ volatile("xsave64 (%0)" : : "r"(area), "a"(xmask), "d"(0) : "memory");
        else
            __asm__ volatile("xrstor64 (%0)" : : "r"(area), "a"(xmask), "d"(0) : "memory");
    } else if (save)
        __asm__ volatile("fxsave64 (%0)" : : "r"(area) : "memory");
    else
        __asm__ volatile("fxrstor64 (%0)" : : "r"(area) : "memory");
}

static int64_t machine(struct sys_context *c)
{
    if (c->regs.rax == PACHA_SYS_TASK && c->regs.rdi == PACHA_TASK_BARRIER) {
        struct task *t = (struct task *)c->target;
        struct address_space *s = t->space;
        /* x86では指定範囲を含む全メモリを同期する。他CPUはカーネルCR3への
         * 切替後に離脱を公開する。呼出CPU自身は既に離脱済みなので別途同期する。
         * 待機中は入口の参照とdrainingでTaskと空間をそれぞれ保持する。 */
        __asm__ volatile("mfence" ::: "memory");
        drain_space(s);
        __asm__ volatile("mfence" ::: "memory");
        if (t->state == EXITED)
            c->runtime->collect = true;
        return t->state == LIVE && t->space == s && !t->replacing ? OK : BUSY;
    }
    if (c->regs.rax == PACHA_SYS_TASK && c->regs.rdi == PACHA_TASK_REPLACE)
        return replace_image(c);
    if (c->regs.rax == PACHA_SYS_IO || c->regs.rax == PACHA_SYS_SYSTEM || c->regs.rax == PACHA_SYS_TIME)
        return system_call(c);
    if (c->regs.rax == PACHA_SYS_TASK || (c->regs.rax == PACHA_SYS_THREAD &&
        (c->regs.rdi == PACHA_THREAD_SIGNAL || c->regs.rdi == PACHA_THREAD_SIGNAL_STATE)))
        return signal_call(c);
    if (c->regs.rax != PACHA_SYS_THREAD)
        return IO;
    if (c->regs.rdi == PACHA_THREAD_SIGNAL_DEFER) {
        ((struct execution *)c)->signals.defer = c->in.value.value;
        return OK;
    }
    if (c->regs.rdi == PACHA_THREAD_ENTER) {
        struct execution *state = (struct execution *)c;
        if (!pku_enabled)
            return DENIED;
        if (state->signals.frame)
            return BUSY;
        /* 配送時に native 権限を戻すため、ゲスト指定のスタックには置けない。 */
        if (state->signals.settings.handler && !state->signals.settings.restore)
            return INVALID;
        state->domain = (struct domain){
            .handler = c->in.domain.handler, .gs = current()->context.gs,
            .pkru = 1, .caller_pkru = state->domain.pkru,
        };
        current()->context = c->in.domain.context;
        return SYS_RESTORED;
    }
    if (c->regs.rdi == PACHA_THREAD_TLS) {
        current()->context.fs = c->in.tls.fs;
        current()->context.gs = c->in.tls.gs;
        return OK;
    }
    return c->regs.rdi == PACHA_THREAD_YIELD ? OK : IO;
}

_Noreturn void return_to_user(void)
{
    struct sys_node *n = current();
    here()->events |= RAN_USER;
    xstate((struct execution *)n->execution, false);
    user_bases(&n->context.fs, false);
    if (pku_enabled) {
        uint32_t pkru = ((struct execution *)n->execution)->domain.pkru;
        __asm__ volatile("wrpkru" : : "a"(pkru), "c"(0), "d"(0) : "memory");
    }
    user_return(&n->context);
}

static void save_user(struct sys_node *n, struct pacha_context *frame)
{
    xstate((struct execution *)n->execution, true);
    if (pku_enabled) {
        struct execution *state = (struct execution *)n->execution;
        uint32_t high;
        __asm__ volatile("rdpkru" : "=a"(state->domain.pkru), "=d"(high) : "c"(0));
    }
    user_bases(&frame->fs, true);
    n->context = *frame;
}

static uint64_t account_entry(uint64_t boundary, bool irq)
{
    struct cpu *cpu = here()->cpu;
    struct lock_guard queue;
    guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
    /* 同時に重みが変更された場合、旧重みで精算済みの時間を二度加算しない。 */
    if (boundary < cpu->since)
        boundary = cpu->since;
    cpu->in_user = false;
    if (irq) {
        check(sched_irq_enter(cpu, boundary, false));
        check(sched_irq_leave(cpu, now()));
    } else {
        check(sched_account(cpu, boundary, false));
    }
    guard_drop(&queue);
    return boundary;
}

static void capture(struct pacha_context *frame, uint64_t irq)
{
    uint64_t boundary = now();
    struct sys_node *n = current();
    space_depart(n->thread.task->space);
    /* IRQの前半はグラフや実行キューの排他に入る前にEOIまで進める。
     * INTxのマスク時だけ、IFを落としたままIOAPICの選択レジスタを排他する。 */
    if (irq && !kernel_irq(irq))
        user_stop(INVALID);
    save_user(n, frame);
    enter();
    account_entry(boundary, irq != 0);
    leave();
}

static void apply(struct sys_context *c, int64_t result)
{
    if (result == SYS_PENDING || result == SYS_EXITED || result == SYS_RESTORED)
        return;
    current()->context.rax = result;
    struct execution *state = (struct execution *)c;
    state->yield = result == OK && c->regs.rax == PACHA_SYS_THREAD &&
                   c->regs.rdi == PACHA_THREAD_YIELD;
}

/* 生成・終了や権限移動のない通信は、Task単位のFD表と端点だけで進める。
 * 入力を検査した結果、別の表にも触れる場合は副作用の発生前に取り直す。 */
static int64_t parallel_call(struct sys_context *c, const struct pacha_regs *regs)
{
    int64_t result = sys_parallel(c, regs);
    if ((result >= 0 || result == SYS_PENDING) && c->regs.rax == PACHA_SYS_IPC &&
        c->regs.rdi >= PACHA_IPC_SEND)
        here()->events |= IPC_LOCAL;
    return result;
}

static void finish_call(struct sys_context *c, const struct pacha_regs *regs, int64_t result)
{
    leave();
    flush_kicks();
    if (result == SYS_RELOCK || c->reap) {
        edit_begin(&graph);
        if (result == SYS_RELOCK) {
            c->local = false;
            int error = regs ? drain_call(c, regs) : OK;
            c->now = now();
            result = error ? error : regs ? pacha_syscall(c, regs) : sys_resume(c);
            if (result == SYS_PENDING)
                observe((struct execution *)c);
        }
        if (c->reap || c->runtime->collect) {
            sys_collect_deferred(c->runtime);
            c->reap = false;
        }
        check_observers();
        edit_end(&graph);
        flush_kicks();
    }
    apply(c, result);
}

void resume_call(struct sys_context *c)
{
    enter();
    c->now = now();
    finish_call(c, NULL, parallel_call(c, NULL));
}

_Noreturn void user_syscall(struct pacha_context *frame)
{
    uint64_t boundary = now();
    struct sys_node *n = current();
    struct sys_context *c = n->execution;
    struct execution *state = (struct execution *)c;
    if (state->domain.handler) {
        /* WRPKRU や GS の変更では native 権限に戻れない。退避した RCX/R11 は
         * ハンドラに渡し、実際の復帰先と GS は ENTER 時のものだけを使う。 */
        space_depart(n->thread.task->space);
        save_user(n, frame);
        n->context.rip = state->domain.handler;
        n->context.gs = state->domain.gs;
        n->context.rflags = 0x202;
        state->domain = (struct domain){.pkru = state->domain.caller_pkru};
        enter();
        account_entry(boundary, false);
        leave();
        schedule();
    }
    /* 編集者はCR3離脱を待ち得る。元の空間に残る間は参加を一度だけ試し、
     * 失敗した場合は待つ前に離脱する。TLS変更は保存済みの文脈へ書き込む。 */
    bool resident = !(frame->rax == PACHA_SYS_THREAD && frame->rdi == PACHA_THREAD_TLS) &&
                    parallel_try_enter(&graph, here()->cpu->id);
    if (!resident) {
        space_depart(n->thread.task->space);
        save_user(n, frame);
        enter();
    }
    c->now = account_entry(boundary, false);
    c->runtime = boot_runtime();
    c->thread = &n->thread;
    c->thread_id = n->id;
    struct sys_node *task = (struct sys_node *)((char *)n->thread.task - offsetof(struct sys_node, task));
    c->task_id = task->id;
    c->weight_limit = n->max_weight;
    struct pacha_regs regs = {frame->rax, frame->rdi, frame->rsi, frame->rdx,
                              frame->r10, frame->r8, frame->r9};
    int64_t result = parallel_call(c, &regs);
    if (resident) {
        /* カーネルは汎用レジスタだけを使い、FSと交換前のGSも変更しない。
         * 同一Threadへ直帰するときだけ実レジスタをそのまま引き継ぐ。
         * 編集・休眠・信号配送へ進む場合は参加を解く前に必ず退避する。 */
        bool yield = result == OK && regs.rax == PACHA_SYS_THREAD && regs.rdi == PACHA_THREAD_YIELD;
        if (result != SYS_RELOCK && result != SYS_PENDING && result != SYS_RESTORED &&
            result != SYS_EXITED && !c->reap && valid_context(frame) && continue_user(n, yield)) {
            frame->rax = result;
            leave();
            flush_kicks();
            /* 単一ステップ時は例外の発生位置を通常復帰と揃える。 */
            if (frame->rflags & 0x100)
                user_return(frame);
            syscall_return(frame);
        }
        space_depart(n->thread.task->space);
        save_user(n, frame);
    }
    finish_call(c, &regs, result);
    schedule();
}

_Noreturn void user_trap(struct pacha_context *frame, uint64_t vector, uint64_t code, uint64_t address)
{
    bool irq = vector >= 32;
    /* #PFの保存時にCPUが立てたRFは、公開ABIの復帰フラグに含めない。 */
    frame->rflags &= ~UINT64_C(0x10000);
    capture(frame, irq ? vector : 0);
    if (irq) {
        here()->timer_irq = vector == IRQ_CLOCK;
        schedule();
    }
    struct sys_node *n = current();
    struct address_space *s = n->thread.task->space;
    bool page_fault = vector == 14 && (code & ~UINT64_C(0x17)) == 0 && (code & 4);
    unsigned access = code & 16 ? VM_EXEC : code & 2 ? VM_WRITE : VM_READ;
    if (page_fault && !(code & 1)) {
        enter();
        bool done = sys_private_fault(boot_runtime(), n->thread.task, address, access);
        leave();
        if (done)
            schedule();
    }
    edit_begin(&graph);
    int error = FAULT;
    if (page_fault) {
        uint64_t request;
        if (access == VM_WRITE && space_replaces(s, address, 1))
            drain_space(s);
        error = space_fault(s, address, access, &request);
        /* 要求発行から登録まで編集権を保持し、供給が先に完了する隙を作らない。
         * TLB同期のAGAINには要求番号がなく、Pagerの応答を待てない。 */
        if (error == AGAIN && request && !n->thread.exiting) {
            struct execution *state = (struct execution *)n->execution;
            error = fault_wait(&n->thread, address, request, &state->fault);
            if (!error) {
                state->call.thread = &n->thread;
                state->address = address;
                state->fault_access = access;
                state->fault_code = (unsigned)code;
                observe(state);
            }
        }
    }
    if (error && !n->thread.exiting) {
        if (!((struct execution *)n->execution)->signals.settings.handler)
            user_fault(n->id, vector, code, frame->rip, address);
        deliver_exception(vector, page_fault ? address : 0, code);
    }
    check_observers();
    edit_end(&graph);
    flush_kicks();
    schedule();
}

extern void release_boot_module(const uint8_t *, size_t);

/* 初期Taskにだけ読取りと転送を許す。元の領域にはローダーのデータが残り得るので、
 * 最終ページもゼロ初期化したフレームへ実データ分だけコピーしてから公開する。
 * 初期Taskはまだ非公開で、失敗時には他の初期資源と同様に起動を中止する。 */
static void install_module(struct sys_context *setup, struct fd_table *files,
                           const uint8_t *data, size_t bytes)
{
    struct sys_node *n = sys_new(setup->runtime, OBJ_MEMORY);
    if (!n)
        user_stop(NO_MEMORY);
    size_t length = (bytes + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    check(memory_create(&n->memory, setup->runtime->vm, boot_factory(), length));
    n->memory.object.flags = SYS_MANAGED;
    /* 共有ページのリストはオフセット順。末尾から挿入すると先頭だけを調べればよい。 */
    while (length) {
        length -= PAGE_SIZE;
        struct memory_record *record;
        uint64_t request;
        check(memory_fault(&n->memory, length, &record, &request));
        size_t part = bytes - length;
        page_copy(frame_data(sys_ram(setup), record->page), data + length,
                  part < PAGE_SIZE ? part : PAGE_SIZE);
    }
    struct capability module = {&n->memory.object, R_READ | R_INSPECT | R_TRANSFER};
    check(fd_install(files, 4, &module, 0));
    release_boot_module(data, bytes);
}

_Noreturn void user_start(uint64_t root, uint32_t mask, const void *image, size_t bytes,
                          const uint8_t *module, size_t module_size)
{
    struct sys_runtime *rt = boot_runtime();
    struct factory *owner = boot_factory();
    kernel_root = root;
    xmask = mask;
    struct cpu *cpu = rt->scheduler->cpus;
    rt->execution_bytes = sizeof(struct execution);
    rt->platform = machine;
    rt->notify = notify_thread;

    /* 初期Taskだけは生成者が存在しない。FD 0を自己参照として渡し、
     * 子の生成や通信路の選択は初期プログラムに任せる。公開前の失敗は起動を止める。 */
    struct sys_node *t = sys_new(rt, OBJ_TASK);
    if (!t)
        user_stop(NO_MEMORY);
    check(sys_space_init(rt, t, owner));
    check(task_create(&t->task, owner));
    t->task.object.flags = SYS_MANAGED;
    check(task_attach_space(&t->task, t->storage));
    struct sys_context setup = { .runtime = rt };
    check(sys_grow(&setup, &t->task.files, PACHA_BATCH));
    struct capability self;
    check(cap_create(&t->task.object, R_MAP | R_SPAWN | R_INSPECT | R_EXEC | R_SIGNAL, &self));
    check(fd_install(&t->task.files, 0, &self, 0));
    check(device_install(rt, &pci_bus, &t->task.files, 1));

    install_system(&t->task.files);
    check(job_root(rt, &t->task, PACHA_INITIAL_JOB));
    struct capability budget;
    check(cap_create(&owner->object, R_DELEGATE | R_TRANSFER | R_INSPECT, &budget));
    check(fd_install(&t->task.files, PACHA_INITIAL_FACTORY, &budget, NO_INHERIT));
    if (module)
        install_module(&setup, &t->task.files, module, module_size);
    const uint64_t code = 0x400000, top = 0x800000;
    const unsigned rw = VM_READ | VM_WRITE, rx = VM_READ | VM_EXEC;
    if (!bytes || bytes > top - 16 * PAGE_SIZE - code)
        user_stop(LIMIT);
    size_t length = (bytes + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    struct vm_region regions[] = {
        {.address = code, .length = length, .protection = rw, .ceiling = rw | rx, .private = true},
        {.address = top - 16 * PAGE_SIZE, .length = 16 * PAGE_SIZE,
         .protection = rw, .ceiling = rw, .private = true},
    };
    uint64_t addresses[2];
    check(space_map(t->storage, regions, 2, addresses));
    struct user_span pin = {0};
    /* 初期像の大きさと一回のユーザーコピーの上限は独立している。 */
    for (size_t offset = 0; offset < bytes; offset += PACHA_IO_BYTES) {
        size_t n = bytes - offset;
        if (n > PACHA_IO_BYTES)
            n = PACHA_IO_BYTES;
        check(user_pin(t->storage, code + offset, n, true, &pin));
        user_write(&pin, (const unsigned char *)image + offset, n);
        user_unpin(&pin);
    }
    check(space_protect(t->storage, code, length, rx));

    struct sys_node *n = sys_new(rt, OBJ_THREAD);
    if (!n)
        user_stop(NO_MEMORY);
    uint32_t count = rt->scheduler->count;
    for (uint32_t i = 0; i < count; ++i)
        n->active[i / 64] |= UINT64_C(1) << (i % 64);
    /* SysVの関数入口と同じ16n+8に置く。戻り先の0番ページは未写像。 */
    check(sys_thread_init(rt, n, &t->task, owner, (count + 63) / 64, code, top - 8, 1024));
    check(thread_add_start(&n->thread));
    check(thread_start(cpu, &n->thread));
    thread_drop_start(&n->thread);
    join_processors(mask);
    schedule();
}
