#define _POSIX_C_SOURCE 200809L
#include "memory_test.h"
#include "ipc.h"
#include <pthread.h>

enum { ROUNDS = 300 };
struct race {
    pthread_barrier_t barrier;
    struct endpoint *endpoint;
    struct thread *caller;
    uint64_t token;
    int expired;
};

static void sync_round(struct race *r)
{
    int result = pthread_barrier_wait(&r->barrier);
    assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *competitor(void *arg)
{
    struct race *r = arg;
    for (unsigned i = 0; i < ROUNDS; ++i) {
        sync_round(r);
        r->expired = wait_expire(r->caller, r->token, 100);
        sync_round(r);
        sync_round(r);
        assert(ipc_notify(r->endpoint, 1) == OK);
        sync_round(r);
    }
    return NULL;
}

/* バリアで試行の境界だけを同期する。完了の勝者と登録の前後は固定しない。 */
void test_channel_races(struct thread *th)
{
    struct fd_table *files = &th->task->files;
    struct fd_entry entries[1];
    struct fd_table server = {0};
    assert(fd_grow(&server, &owner, entries, 1) == OK);
    uint32_t ids[2];
    assert(ipc_open(&ram, &owner, files, 1, false, ids) == OK);
    struct endpoint *e = (struct endpoint *)files->slots[ids[0]].cap.object;
    struct race r = { .caller = th, .endpoint = e };
    assert(!pthread_barrier_init(&r.barrier, NULL, 2));
    pthread_t other;
    assert(!pthread_create(&other, NULL, competitor, &r));
    struct ipc_capacity cap = {16, 1};
    struct ipc_message m = ipc_words(7, 8);
    struct lock_guard guard;
    struct klock table_lock = {0};
    for (unsigned i = 0; i < ROUNDS; ++i) {
        struct ipc_result reply, request;
        assert(lock_enter(lock_current(), &guard, &table_lock, LOCK_FD, 1) == OK);
        assert(ipc_call(e, th, &m, cap, &reply, 100, 72) == OK);
        assert(lock_current()->top == &guard);
        assert(lock_leave(lock_current(), &guard) == OK);
        assert(ipc_receive(e, &server, cap, &request, NULL) == OK);
        r.token = th->wait.token;
        sync_round(&r);
        int result = ipc_reply(&server, request.reply_fd, &m);
        sync_round(&r);
        int outcome;
        assert(wait_take(th, r.token, &outcome) == OK);
        assert(reply.flags == IPC_DELIVERED);
        if (result == OK) {
            assert(r.expired == CLOSED && outcome == OK && reply.message.size == 16);
        } else {
            assert(result == CLOSED && r.expired == OK && outcome == TIMEOUT);
            struct capability stale;
            assert(fd_close(&server, request.reply_fd, &stale) == OK && !cap_drop(&stale));
        }
        assert(!e->head && !e->source.attached);
        sync_round(&r);
        uint64_t bits;
        struct ipc_wait wait = {th, 100, 72};
        int registration = ipc_take(e, 1, &bits, &wait);
        sync_round(&r);
        if (registration == IPC_WAITING) {
            assert(wait_take(th, th->wait.token, &outcome) == OK && outcome == OK);
            assert(ipc_take(e, 1, &bits, NULL) == OK);
        } else {
            assert(registration == OK && th->wait.state == IDLE);
        }
        assert(bits == 1 && !e->pending);
    }
    assert(!pthread_join(other, NULL) && !pthread_barrier_destroy(&r.barrier));
    struct factory *last;
    struct capability endpoint;
    assert(fd_close(files, ids[0], &endpoint) == OK && cap_drop(&endpoint) == &e->object);
    ipc_shutdown(e);
    assert(ipc_reap(&ram, e) == OK);
    assert(fd_destroy(&server, &last) == OK && !last);
    puts("300 reply/timeout and 300 registration/notification races passed");
}
