#include <assert.h>
#include <pacha/channel.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { endpoint = 4, warm = 64, samples = 1000 };

static long long now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void take(int fd, int poll)
{
    uint64_t bits;
    if (poll) {
        struct pacha_watch w = {fd, PACHA_READABLE | PACHA_PEER_CLOSED};
        struct pacha_once wait = {{(uintptr_t)&w, 1}, PACHA_FOREVER};
        assert(pacha_sys_wait_once(wait) > 0);
    }
    assert(!ipc_take(fd, 1, poll ? 0 : PACHA_FOREVER, &bits) && bits == 1);
}

static void echo(void)
{
    for (int mode = 0; mode < 2; ++mode) {
        for (int i = 0; i < warm + samples; ++i) {
            take(endpoint, mode);
            assert(!ipc_notify(endpoint, 1));
        }
    }
    for (int i = 0; i < warm + samples; ++i) {
        struct ipc_inbox box = IPC_INBOX_INIT;
        struct pacha_receive limit = {64, 0, PACHA_FOREVER};
        assert(!ipc_receive(endpoint, limit, &box));
        assert(!ipc_reply(&box, &box.delivery.message));
        ipc_release(&box);
    }
}

static void report(const char *cpu, const char *name, long long ns)
{
    char line[64];
    int n = snprintf(line, sizeof line, "NS %s %s %lld\n", cpu, name, ns);
    struct pacha_message msg;
    assert(n > 0 && n < (int)sizeof line);
    assert(!ipc_message(&msg, line, n));
    assert(!ipc_send(5, &msg));
}

#define TIME(name, action) do { \
    long long start = 0; \
    for (int i = -warm; i < samples; ++i) { \
        if (!i) start = now(); \
        action; \
    } \
    report(argv[0], name, (now() - start) / samples); \
} while (0)

static void observer(int width)
{
    struct pacha_table_info table;
    assert(!pacha_sys_fd_table((struct pacha_value){64}, &table));
    struct pacha_watch watches[16] = {{endpoint, PACHA_READABLE}};
    struct pacha_pair pairs[15];
    for (int i = 0; i < 15; ++i) {
        assert(!ipc_pair(1, PACHA_R_SEND, PACHA_R_RECV | PACHA_R_WAIT, &pairs[i]));
        watches[i + 1] = (struct pacha_watch){pairs[i].second, PACHA_READABLE};
    }
    assert(!ipc_notify(endpoint, 1));
    struct pacha_once wait = {{(uintptr_t)watches, width}, PACHA_FOREVER};
    assert(pacha_sys_wait_once(wait) == 1);
    for (int i = 0; i < 15; ++i) {
        assert(!pacha_sys_fd_close(pairs[i].first));
        assert(!pacha_sys_fd_close(pairs[i].second));
    }
}

int main(int argc, char **argv)
{
    assert(argc == 1);
    if (!strcmp(argv[0], "observer") || !strcmp(argv[0], "single")) {
        observer(!strcmp(argv[0], "single") ? 1 : 16);
        return 0;
    }
    if (!strcmp(argv[0], "echo")) {
        echo();
        return 0;
    }
    struct pacha_ids ids;
    struct pacha_table_info table;
    TIME("self", assert(!pacha_sys_thread_self(&ids)));
    TIME("fd_table", assert(!pacha_sys_fd_table((struct pacha_value){0}, &table)));
    TIME("yield", assert(!pacha_sys_thread_yield()));
    struct pacha_pair pair;
    uint64_t rights = PACHA_R_SEND | PACHA_R_RECV | PACHA_R_WAIT;
    assert(!ipc_pair(1, rights, rights, &pair));
    TIME("ready", {
        assert(!ipc_notify(pair.first, 1));
        take(pair.second, 0);
    });
    TIME("ready_poll", {
        assert(!ipc_notify(pair.first, 1));
        take(pair.second, 1);
    });
    assert(!pacha_sys_fd_close(pair.first));
    assert(!pacha_sys_fd_close(pair.second));
    for (int mode = 0; mode < 2; ++mode) {
        TIME(mode ? "ping_poll" : "ping", {
            assert(!ipc_notify(endpoint, 1));
            take(endpoint, mode);
        });
    }
    struct pacha_message message;
    char data[64] = {1};
    assert(!ipc_message(&message, data, sizeof data));
    struct pacha_receive limit = {64, 0, PACHA_FOREVER};
    TIME("rpc", {
        struct ipc_inbox box = IPC_INBOX_INIT;
        assert(!ipc_call(endpoint, &message, limit, &box));
        assert(box.delivery.message.size == sizeof data && box.delivery.message.data[0] == 1);
        ipc_release(&box);
    });
    return 0;
}
