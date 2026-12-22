#include "shell.h"
#include "../../../../termd/include/termd/client_native.h"

/* 実験用のUART多重化。行編集とエコーはPTYに任せる。 */
static struct shell connect_shell(void)
{
    /* サービスの端点を受け取ってからPTYを作り、slaveだけを初期Taskへ渡す。 */
    struct session_response prepared;
    int port = session_prepare(5, "shell", now() + 10000000000, &prepared);
    if (port < 0) fprintf(stderr, "Session preparation failed (%d)\n", port);
    CHECK(port >= 0);
    int pair[2];
    int rc = term_open(port, pair);
    if (rc) fprintf(stderr, "PTY open failed (%d)\n", rc);
    CHECK(!rc);
    struct winsize size = {.ws_row = 24, .ws_col = 80};
    CHECK(!term_ioctl(pair[0], TIOCSWINSZ, &size));
    struct session_request req = {.operation = SESSION_START, .id = prepared.id, .terminal = 1};
    struct session_response reply;
    CHECK(!session_call_with_input(5, pair[1], 8, &req, now() + 2000000000, &reply));
    CHECK(!pacha_sys_fd_close(pair[1]));
    CHECK(!reply.status && reply.id == prepared.id);
    return (struct shell){reply.id, pair[0], port};
}

static int drain(int master)
{
    unsigned char buf[56];
    for (int i = 0; i < 32; ++i) {
        int n = term_io(master, TERM_READ, buf, sizeof buf);
        if (n == -EAGAIN) return 1;
        if (n <= 0) return 0;
        CHECK(write(1, buf, n) == n);
    }
    return 2;
}

int main(void)
{
    struct shell shells[] = {connect_shell(), connect_shell()};
    for (int i = 0; i < 2; ++i) await(shells[i], SESSION_RUNNING);
    fprintf(stderr, "\nTwo shells ready. Ctrl+] then a, b or q.\nA> ");
    int selected = 0, escape = 0;
    for (;;) {
        int master = shells[selected].writer;
        /* 先に通知を消し、それからキューを調べる。確認後の到着はwaitが拾う。 */
        uint64_t bits;
        ipc_take(master, UINT64_MAX, 0, &bits);
        int drained = drain(master);
        if (!drained) {
            pacha_sys_fd_close(master);
            CHECK(!pacha_sys_fd_close(shells[selected].port));
            shells[selected].writer = -1;
            fprintf(stderr, "\nShell %c closed\n", 'A' + selected);
            selected ^= 1;
            if (shells[selected].writer < 0) break;
            continue;
        }
        unsigned char c;
        ssize_t n = read(0, &c, 1);
        if (!n) break;
        if (n < 0) {
            CHECK(errno == EAGAIN);
            if (drained == 2) continue;
            _Alignas(8) struct pacha_watch watches[] = {
                {0, PACHA_READABLE | PACHA_PEER_CLOSED},
                {master, PACHA_READABLE | PACHA_PEER_CLOSED},
            };
            struct pacha_once wait = {{(uintptr_t)watches, 2}, PACHA_FOREVER};
            CHECK(pacha_sys_wait_once(wait) >= 0);
            continue;
        }
        if (escape) {
            escape = 0;
            if (c == 'q') break;
            if (c == 'a' || c == 'b') {
                if (shells[c - 'a'].writer >= 0) selected = c - 'a';
                fprintf(stderr, "\n%c> ", 'A' + selected);
                continue;
            }
        } else if (c == 29) {
            escape = 1;
            continue;
        }
        CHECK(term_io(master, TERM_WRITE, &c, 1) == 1);
    }
    for (int i = 0; i < 2; ++i) {
        if (shells[i].writer < 0) continue;
        struct session_request req = {.operation = SESSION_STOP, .id = shells[i].id};
        struct session_response reply;
        CHECK(!session_call(5, &req, now() + 2000000000, &reply));
        CHECK(!reply.status || reply.status == PACHA_CLOSED);
        pacha_sys_fd_close(shells[i].writer);
        pacha_sys_fd_close(shells[i].port);
    }
    for (int i = 0; i < 2; ++i) await(shells[i], PACHA_CLOSED);
    CHECK(!capsule_ready());
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 1;
}
