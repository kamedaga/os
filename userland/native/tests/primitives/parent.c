#include <assert.h>
#include <pacha/capsule.h>
#include <pacha/channel.h>
#include <stdio.h>
#include <time.h>
#include <pacha/invoke.h>
#include <sys/mman.h>

extern const unsigned char service[], service_end[];

static void launch(struct capsule_task *child, const char *name, unsigned cpu, int fd, uint64_t rights, int output)
{
    struct capsule_spec spec = {
        .name = name, .elf = service, .size = (uintptr_t)service_end - (uintptr_t)service,
        .cpu = cpu,
    };
    if (output >= 0) assert(!capsule_grant(&spec, output, 5, PACHA_R_SEND));
    assert(!capsule_grant(&spec, fd, 4, rights));
    assert(!capsule_task_spawn(&spec, child));
    assert(!pacha_sys_fd_close(fd));
}

static void join(struct capsule_task *child)
{
    int result;
    assert(!capsule_task_wait(child, PACHA_FOREVER, &result) && !result);
    assert(!capsule_task_close(child));
}

static long long now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static long long self_cost(struct pacha_ids *out)
{
    long long begin = now();
    for (int i = 0; i < 2000; ++i)
        assert(!pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_SELF, PACHA_NO_FD, NULL, 0, out, sizeof *out));
    return (now() - begin) / 2000;
}

__attribute__((noinline)) static long long deep_cost(void)
{
    struct pacha_ids area[512];
    // Keep both ends live so the output lies below the initial stack page.
    __asm__ volatile("" : : "r"(&area[511]) : "memory");
    return self_cost(&area[0]);
}

static void check_cost(int observers, int width)
{
    struct pacha_pair pair;
    assert(!ipc_pair(1, PACHA_R_SEND, PACHA_R_RECV | PACHA_R_WAIT, &pair));
    assert(!ipc_notify(pair.first, 1));
    struct pacha_watch w = {pair.second, PACHA_READABLE};
    struct pacha_once wait = {{(uintptr_t)&w, 1}, 0};
    struct pacha_ids ids;
    struct pacha_ids *anon = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(anon != MAP_FAILED);
    *anon = (struct pacha_ids){0};
    long long a = now();
    for (int i = 0; i < 2000; ++i) assert(!pacha_sys_thread_self(&ids));
    long long b = now();
    for (int i = 0; i < 2000; ++i) assert(pacha_sys_wait_once(wait) == 1);
    long long c = now();
    for (int i = 0; i < 2000; ++i) assert(!pacha_sys_thread_yield());
    long long d = now();
    long long mapped = self_cost(anon);
    long long stack = self_cost(&ids);
    long long deep = deep_cost();
    printf("WATCH %d %d %lld %lld %lld %lld %lld %lld\n", width, observers,
           (b-a)/2000, (c-b)/2000, (d-c)/2000, mapped, stack, deep);
    assert(!munmap(anon, 4096));
    assert(!pacha_sys_fd_close(pair.first) && !pacha_sys_fd_close(pair.second));
}

static void unrelated_waiters(int width)
{
    struct pacha_table_info table;
    assert(!pacha_sys_fd_table((struct pacha_value){128}, &table));
    struct capsule_task children[32];
    int control[32];
    uint64_t rights = PACHA_R_SEND | PACHA_R_RECV | PACHA_R_WAIT;
    check_cost(0, width);
    for (int i = 0; i < 32; ++i) {
        struct pacha_pair pair;
        assert(!ipc_pair(1, rights, rights | PACHA_R_TRANSFER, &pair));
        children[i] = (struct capsule_task)CAPSULE_TASK_INIT;
        launch(&children[i], width == 1 ? "single" : "observer", 0, pair.second, rights, -1);
        control[i] = pair.first;
        uint64_t bits;
        assert(!ipc_take(control[i], 1, PACHA_FOREVER, &bits));
        if (i == 0 || i == 3 || i == 7 || i == 15 || i == 31) check_cost(i+1, width);
    }
    for (int i = 0; i < 32; ++i) {
        assert(!ipc_notify(control[i], 1));
        join(&children[i]);
        assert(!pacha_sys_fd_close(control[i]));
    }
    check_cost(0, width);
}

int main(void)
{
    struct pacha_system_info system;
    assert(!pacha_sys_system_info(&system));
    for (unsigned cpu = 0; cpu < 2 && cpu < system.cpus; ++cpu) {
        struct pacha_pair pair, results;
        assert(!ipc_pair(16, PACHA_R_RECV, PACHA_R_SEND | PACHA_R_TRANSFER, &results));
        uint64_t server = PACHA_R_SEND | PACHA_R_RECV | PACHA_R_WAIT;
        uint64_t client = server | PACHA_R_CALL;
        assert(!ipc_pair(1, client | PACHA_R_TRANSFER, server | PACHA_R_TRANSFER, &pair));
        struct capsule_task a = CAPSULE_TASK_INIT, b = CAPSULE_TASK_INIT;
        launch(&a, "echo", cpu, pair.second, server, -1);
        launch(&b, cpu ? "split" : "same", 0, pair.first, client, results.second);
        join(&b);
        join(&a);
        for (int i = 0; i < 8; ++i) {
            struct ipc_inbox box = IPC_INBOX_INIT;
            struct pacha_receive limit = {64, 0, 0};
            assert(!ipc_receive(results.first, limit, &box));
            printf("%.*s", (int)box.delivery.message.size, (char *)box.delivery.message.data);
            ipc_release(&box);
        }
        assert(!pacha_sys_fd_close(results.first));
        assert(!pacha_sys_fd_close(results.second));
    }
    unrelated_waiters(1);
    unrelated_waiters(16);
    puts("PRIMITIVES_DONE");
    return 0;
}
