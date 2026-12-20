#include "test.h"

/* 順序が決まった二組と独立した二イベントの全順序を、本番のC関数で再生する。
 * 各イベントは排他によって直列化された一回の遷移に対応する。 */
enum event { PARK_NOW, SAVED, REPLACE, CANCEL, IRQ, EXPIRE, EVENTS };
static enum event order[EVENTS];
static unsigned runs;

static void replay(void)
{
    struct factory f;
    struct task t;
    struct thread th;
    struct cpu cpu;
    struct scheduler s;
    struct fd_entry slot;
    struct fd_key key;
    struct capability cap;
    uint64_t token, id = 0;
    int result;
    factory_root(&f, ROOM);
    sched_init(&s, &cpu, 1);
    assert(task_create(&t, &f) == OK);
    assert(fd_grow(&t.files, &f, &slot, 1) == OK);
    assert(cap_create(&t.object, R_DUP | R_WAIT, &cap) == OK);
    assert(fd_install(&t.files, 0, &cap, 0) == OK);
    assert(fd_watch(&t.files, 0, &key) == OK);
    assert(thread_create(&th, &t, &f, ALL_CPUS) == OK);
    assert(thread_add_start(&th) == OK && thread_start(sched_target(&s, &th), &th) == OK);
    thread_drop_start(&th);
    assert(sched_dispatch(&cpu, 0) == OK);

    assert(wait_begin(&th, 0, &token) == OK);
    assert(wait_complete(&th, token, OK) == OK);
    assert(wait_arm(&th, token, false, 1) == OK);
    assert(wait_take(&th, token, &result) == OK && result == OK);
    assert(wait_begin(&th, 1, &token) == OK && wait_abort(&th, token) == OK);
    assert(wait_begin(&th, 10, &token) == OK && wait_arm(&th, token, false, 1) == OK);
    assert(wait_complete(&th, token - 1, OK) == CLOSED);
    assert(wait_expire(&th, token, 9) == AGAIN);

    int winner = BUSY;
    bool replaced = false;
    for (int i = 0; i < EVENTS; ++i) {
        int outcome = BUSY;
        int status = CLOSED;
        switch (order[i]) {
        case PARK_NOW:
            assert(sched_save(&cpu, PARK, 1, false, &id) == (winner == BUSY ? OK : AGAIN));
            break;
        case SAVED:
            if (id)
                assert(sched_saved(&cpu, id) == OK);
            break;
        case REPLACE:
            assert(fd_replace(&t.files, 0, 0, R_WAIT, 0, &cap) == OK);
            assert(!cap_drop(&cap));
            replaced = true;
            break;
        case CANCEL:
        case IRQ:
            outcome = replaced ? CANCELLED : OK;
            status = wait_event(&th, token, key, true);
            break;
        case EXPIRE:
            outcome = TIMEOUT;
            status = wait_expire(&th, token, 10);
            break;
        case EVENTS:
            assert(false);
        }
        if (outcome != BUSY) {
            assert(status == (winner == BUSY ? OK : CLOSED));
            if (status == OK) {
                winner = outcome;
                if (th.state == BLOCKED)
                    assert(sched_wake(sched_target(&s, &th), &th) == OK);
            }
        }
        assert(cpu.queued == (th.state == READY));
        assert((cpu.current == &th) == (th.state == RUNNING || th.state == SAVING));
    }
    if (th.state == READY)
        assert(sched_dispatch(&cpu, 11) == OK);
    assert(th.state == RUNNING && wait_take(&th, token, &result) == OK);
    assert(result == winner && wait_take(&th, token, &result) == AGAIN);
    assert(fd_close(&t.files, 0, &cap) == OK && !cap_drop(&cap));
    assert(task_exit(&t, 0) == OK);
    assert(sched_save(&cpu, EXIT_THREAD, 12, true, &id) == OK);
    assert(sched_saved(&cpu, id) == OK);
    release_thread(&th);
    release_task(&t);
    check_empty(&f);
    ++runs;
}

static void permute(unsigned depth, unsigned seen)
{
    if (depth == EVENTS) {
        replay();
        return;
    }
    for (unsigned i = 0; i < EVENTS; ++i) {
        if (seen & (1u << i))
            continue;
        if ((i == SAVED && !(seen & (1u << PARK_NOW))) ||
            (i == CANCEL && !(seen & (1u << REPLACE))))
            continue;
        order[depth] = (enum event)i;
        permute(depth + 1, seen | (1u << i));
    }
}

static void subscriptions(void)
{
    struct scheduler s;
    struct cpu cpu;
    struct factory f;
    struct task t;
    struct thread th;
    struct fd_entry slot;
    struct capability cap;
    struct subscription sub = {0};
    struct timer_queue timers = {0};
    struct alarm first = {0}, second = {0};
    struct fd_key key;
    uint32_t number = 0;
    uint64_t id, token;
    int result;
    factory_root(&f, ROOM);
    sched_init(&s, &cpu, 1);
    assert(task_create(&t, &f) == OK);
    assert(fd_grow(&t.files, &f, &slot, 1) == OK);
    assert(cap_create(&t.object, R_DUP | R_WAIT, &cap) == OK);
    assert(fd_install(&t.files, 0, &cap, 0) == OK);
    assert(thread_create(&th, &t, &f, ALL_CPUS) == OK);
    assert(thread_add_start(&th) == OK && thread_start(sched_target(&s, &th), &th) == OK);
    thread_drop_start(&th);
    assert(sched_dispatch(&cpu, 0) == OK);
    assert(wait_bind(&sub, &t.files, &number, &key, 1) == OK);
    assert(wait_next(&sub, &th, 20, &token) == OK);
    assert(wait_next(&sub, &th, 1, &token) == BUSY);

    /* 登録途中のタイマー割込みで登録処理自体が休眠すると、誰も登録を完了できない。 */
    assert(sched_save(&cpu, PREEMPT, 1, true, &id) == OK);
    assert(sched_saved(&cpu, id) == OK && th.state == READY);
    assert(sched_dispatch(&cpu, 2) == OK);
    assert(wait_arm(&th, token, false, 2) == OK);
    assert(timer_arm(&timers, &first, &th) == OK);
    assert(wait_cancel(&sub) == OK);
    assert(wait_finish(&sub, &th, token) == OK);
    assert(wait_take(&th, token, &result) == OK && result == CANCELLED);

    assert(wait_next(&sub, &th, 10, &token) == OK);
    assert(wait_arm(&th, token, false, 3) == OK);
    assert(timer_arm(&timers, &second, &th) == OK);
    assert(sched_deadline(&cpu, &timers) == 10);
    assert(timer_pop(&timers, 9) == NULL);
    assert(timer_pop(&timers, 10) == &second);
    assert(wait_expire(&th, second.token, 10) == OK);
    assert(wait_finish(&sub, &th, token) == OK);
    assert(wait_take(&th, token, &result) == OK && result == TIMEOUT);

    assert(wait_next(&sub, &th, UINT64_MAX, &token) == OK);
    assert(wait_arm(&th, token, false, 11) == OK);
    assert(timer_pop(&timers, 20) == &first);
    assert(wait_expire(&th, first.token, 20) == CLOSED);
    assert(sched_save(&cpu, PARK, 21, false, &id) == OK);
    assert(sched_saved(&cpu, id) == OK && th.state == BLOCKED);
    assert(task_stop(&t, true) == OK);
    assert(fd_replace(&t.files, 0, 0, R_WAIT, 0, &cap) == OK);
    assert(!cap_drop(&cap));
    assert(sched_wake(sched_target(&s, &th), &th) == BUSY);
    assert(task_stop(&t, false) == OK);
    assert(sched_wake(sched_target(&s, &th), &th) == OK && sched_dispatch(&cpu, 22) == OK);
    assert(wait_finish(&sub, &th, token) == OK);
    assert(wait_take(&th, token, &result) == OK && result == CANCELLED);
    assert(wait_next(&sub, &th, 23, &token) == CANCELLED);
    assert(wait_unbind(&sub) == OK);
    assert(fd_close(&t.files, 0, &cap) == OK && !cap_drop(&cap));
    assert(task_exit(&t, 0) == OK);
    assert(sched_save(&cpu, EXIT_THREAD, 23, false, &id) == OK);
    assert(sched_saved(&cpu, id) == OK);
    release_thread(&th);
    release_task(&t);
    check_empty(&f);
}

void test_orders(void)
{
    subscriptions();
    permute(0, 0);
    assert(runs == 180);
    printf("%u wait/save/FD interleavings passed\n", runs);
}
