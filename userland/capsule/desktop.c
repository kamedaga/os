#include "../sessiond/include/client.h"
#include "../sessiond/include/transport.h"
#include "../termd/include/termd/client_native.h"
#include <pacha/capsule.h>
#include <stdio.h>
#include <unistd.h>

enum { SESSIONS = 5, PTMX = 6 };

/* UARTは前景のmaster一つに接続する。端末処理とジョブ制御はPTY側に任せる。 */
static int enter(int manager, int port, uint64_t id, int control)
{
    int pair[2] = {-1, -1};
    int rc = 0;
    if (port >= 0) {
        rc = term_open(port, pair);
        if (rc) return rc;
        struct winsize size = {.ws_row = 24, .ws_col = 80};
        rc = term_ioctl(pair[0], TIOCSWINSZ, &size);
    }
    struct session_request request = {
        .operation = id ? SESSION_ENTER : SESSION_DESKTOP, .id = id
    };
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    if (port >= 0) ipc_attach(&msg, pair[1], PACHA_R_CALL | PACHA_R_TRANSFER);
    ipc_attach(&msg, control, CAP_SEND_GRANT);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct session_response reply;
    struct pacha_receive limit = {sizeof reply, 0, PACHA_FOREVER};
    if (!rc) rc = ipc_call(manager, &msg, limit, &box);
    if (!rc && box.delivery.message.size != sizeof reply) rc = -EIO;
    if (!rc) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
        rc = reply.status;
    }
    ipc_release(&box);
    if (port < 0) return rc;
    pacha_sys_fd_close(pair[1]);
    if (rc) pacha_sys_fd_close(pair[0]);
    return rc ? rc : pair[0];
}

static int interact(int master, int commands, int manager);
static int command(int fd, int manager);

static int reserve_channels(void)
{
    /* 前景を重ねた分だけ管理端、返信権、PTYを保持する。 */
    struct pacha_table_info table;
    if (pacha_sys_fd_table((struct pacha_value){0}, &table)) return -EIO;
    if (table.free < 12 && pacha_sys_fd_table((struct pacha_value){table.capacity + 16}, &table))
        return -EMFILE;
    return 0;
}

static int headless(int commands, int manager, int job)
{
    _Alignas(8) struct pacha_watch watches[] = {
        {commands, PACHA_READABLE | PACHA_PEER_CLOSED}, {job, PACHA_EXITED},
    };
    struct pacha_once wait = {{(uintptr_t)watches, 2}, PACHA_FOREVER};
    for (;;) {
        int rc = pacha_sys_wait_once(wait);
        if (rc == PACHA_AGAIN) continue;
        if (rc < 0) return -EIO;
        rc = command(commands, manager);
        if (rc == PACHA_CLOSED || rc == PACHA_AGAIN) return 0;
        if (rc) return -EIO;
    }
}

static int foreground(int manager, const struct pacha_message *msg, uint64_t id)
{
    if (msg->count != 2 && msg->count != 3) return -EIO;
    int port = msg->count == 3 ? (int)msg->fd[0] : -1;
    int child = msg->fd[msg->count - 2];
    int job = msg->fd[msg->count - 1];
    /* 前景ごとに専用の入口を作り、転送先を子の管理端に固定する。 */
    struct pacha_pair channel;
    int rc = ipc_pair(4, CAP_SEND_GRANT, PACHA_R_RECV | PACHA_R_WAIT, &channel);
    if (!rc) {
        int master = enter(manager, port, id, channel.first);
        pacha_sys_fd_close(channel.first);
        if (master < 0) rc = master;
        else {
            rc = reserve_channels();
            if (!rc) rc = port < 0 ? headless(channel.second, child, job)
                                   : interact(master, channel.second, child);
            if (port >= 0) pacha_sys_fd_close(master);
        }
        pacha_sys_fd_close(channel.second);
    }
    if (rc) {
        struct session_request stop = {.operation = SESSION_STOP, .id = id};
        struct session_response reply;
        session_call(manager, &stop, PACHA_FOREVER, &reply);
    }
    _Alignas(8) struct pacha_watch watch = {job, PACHA_EXITED};
    struct pacha_once wait = {{(uintptr_t)&watch, 1}, PACHA_FOREVER};
    if (pacha_sys_wait_once(wait) < 0) return -EIO;
    struct pacha_job_info info;
    if (pacha_sys_job_query(job, &info)) return -EIO;
    return rc ? rc : info.reason;
}

static int command(int fd, int manager)
{
    struct ipc_inbox client = IPC_INBOX_INIT, result = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, 0};
    int rc = ipc_receive(fd, limit, &client);
    if (rc) return rc;
    struct cap_answer answer = {.status = -EPERM};
    struct pacha_message request = client.delivery.message;
    if (request.count != 2 || request.rights[1] != PACHA_R_WRITE) {
        ipc_release(&client);
        return 0;
    }
    int completion = request.fd[1];
    if (request.size == sizeof(struct cap_command) && request.rights[0] == CAP_BUFFER_GRANT) {
        request.count = 1;
        request.rights[0] = CAP_BUFFER_RIGHTS;
        limit = (struct pacha_receive){sizeof answer, 3, PACHA_FOREVER};
        rc = ipc_call(manager, &request, limit, &result);
        if (!rc && result.delivery.message.size == sizeof answer) {
            memcpy(&answer, result.delivery.message.data, sizeof answer);
            if (!answer.status && (answer.op == CAP_RUN || answer.op == CAP_EXEC))
                answer.status = foreground(manager, &result.delivery.message, answer.id);
        } else answer.status = -EIO;
    }
    ipc_release(&result);
    struct pacha_range range = {(uintptr_t)&answer, sizeof answer};
    struct pacha_list bytes = {(uintptr_t)&range, 1};
    pacha_sys_io_write(completion, bytes);
    ipc_release(&client);
    return 0;
}

static int interact(int master, int commands, int manager)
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
        if (commands >= 0 && !command(commands, manager)) continue;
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
            {commands, PACHA_READABLE | PACHA_PEER_CLOSED},
        };
        struct pacha_once wait = {{(uintptr_t)watches, commands < 0 ? 2 : 3}, PACHA_FOREVER};
        int rc = pacha_sys_wait_once(wait);
        if (rc < 0 && rc != PACHA_AGAIN) return rc;
    }
}

int main(void)
{
    struct pacha_pair channel;
    if (ipc_pair(4, CAP_SEND_GRANT, PACHA_R_RECV | PACHA_R_WAIT, &channel))
        return 1;
    int master = enter(SESSIONS, PTMX, 0, channel.first);
    pacha_sys_fd_close(channel.first);
    if (master < 0) {
        fprintf(stderr, "Desktop launch failed (%d)\n", master);
        return 1;
    }
    fprintf(stderr, "Desktop terminal ready. Ctrl+] then q to stop.\n");
    if (reserve_channels()) return 1;
    interact(master, channel.second, SESSIONS);
    pacha_sys_fd_close(master);
    pacha_sys_fd_close(channel.second);
    if (capsule_ready()) return 1;
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 1;
}
