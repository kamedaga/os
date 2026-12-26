#include "../sessiond/include/client.h"
#include "../sessiond/include/transport.h"
#include "../termd/include/termd/client_native.h"
#include <pacha/capsule.h>
#include <stdio.h>
#include <unistd.h>

enum { SESSIONS = 5, PTMX = 6 };

/* UARTは前景のmaster一つに接続する。端末処理とジョブ制御はPTY側に任せる。 */
static int start_desktop(void)
{
    int pair[2];
    int rc = term_open(PTMX, pair);
    if (rc) {
        return rc;
    }
    struct winsize size = {.ws_row = 24, .ws_col = 80};
    rc = term_ioctl(pair[0], TIOCSWINSZ, &size);
    struct session_request request = {.operation = SESSION_DESKTOP};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    ipc_attach(&msg, pair[1], PACHA_R_CALL | PACHA_R_TRANSFER);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct session_response reply;
    struct pacha_receive limit = {sizeof reply, 0, PACHA_FOREVER};
    if (!rc) rc = ipc_call(SESSIONS, &msg, limit, &box);
    if (!rc && box.delivery.message.size != sizeof reply) rc = -EIO;
    if (!rc) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
        rc = reply.status;
    }
    ipc_release(&box);
    pacha_sys_fd_close(pair[1]);
    if (rc) pacha_sys_fd_close(pair[0]);
    return rc ? rc : pair[0];
}

static int interact(int master)
{
    int escape = 0;
    for (;;) {
        uint64_t bits;
        ipc_take(master, UINT64_MAX, 0, &bits);
        unsigned char data[56];
        int n = term_io(master, TERM_READ, data, sizeof data);
        if (n > 0) {
            if (write(1, data, n) != n) return -EIO;
            continue;
        }
        if (n != -EAGAIN) return 0;
        unsigned char c;
        if (read(0, &c, 1) == 1) {
            if (escape && c == 'q') return -ECANCELED;
            escape = c == 29;
            if (!escape && term_io(master, TERM_WRITE, &c, 1) != 1) return -EIO;
            continue;
        }
        _Alignas(8) struct pacha_watch watches[] = {
            {0, PACHA_READABLE | PACHA_PEER_CLOSED},
            {master, PACHA_READABLE | PACHA_PEER_CLOSED},
        };
        struct pacha_once wait = {{(uintptr_t)watches, 2}, PACHA_FOREVER};
        int rc = pacha_sys_wait_once(wait);
        if (rc < 0 && rc != PACHA_AGAIN) return rc;
    }
}

int main(void)
{
    int master = start_desktop();
    if (master < 0) {
        fprintf(stderr, "Desktop launch failed (%d)\n", master);
        return 1;
    }
    fprintf(stderr, "Desktop terminal ready. Ctrl+] then q to stop.\n");
    interact(master);
    pacha_sys_fd_close(master);
    if (capsule_ready()) return 1;
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 1;
}
