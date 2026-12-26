#define _GNU_SOURCE
#include "../../../termd/include/termd/client_native.h"
#include <termios.h>
#include <stdbool.h>
#include "descriptors.h"
#include "../../../filed/include/filed/client.h"
#include "../../../sessiond/include/transport.h"
#include <errno.h>

int __pacha_files_export(int, struct ipc_inbox *, uint64_t *);

/* 委譲には独立した FileD 端点を使う。起動失敗時はこの端点を閉じると
 * 未使用の票も失効し、送信元のファイルはそのまま使える。 */
static int offer(struct cap_plan *plan, struct open_file *copy)
{
    int native = native_file(plan->guest_fd);
    if (native < 3 || description_for(plan->guest_fd)) {
        return -EBADF;
    }
    struct ipc_inbox box = IPC_INBOX_INIT;
    uint64_t handle;
    int error = __pacha_files_export(native, &box, &handle);
    if (!error) {
        error = file_import(&box, copy);
    }
    ipc_release(&box);
    if (error) {
        return error;
    }

    error = file_call(copy, (struct file_request){.op = FILE_DELEGATE}, NULL);
    if (!error) {
        memcpy(&plan->ticket, copy->window, sizeof plan->ticket);
    }
    return error;
}

/* 管理端は監督側だけが持つ。要求ごとの返信先で前景の終了を待つ。 */
static int submit(int memory, size_t bytes, int completion, bool plain)
{
    struct cap_command command = {.op = CAP_COMMAND, .size = bytes, .plain = plain};
    struct pacha_message request;
    ipc_message(&request, &command, sizeof command);
    ipc_attach(&request, memory, CAP_BUFFER_GRANT);
    ipc_attach(&request, completion, CAP_RESULT_GRANT);

    struct lprs_response response = {.result = -EIO};
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof response, 0, PACHA_FOREVER};
    int error = ipc_call(job_port(), &request, limit, &box);
    if (!error && box.delivery.message.size == sizeof response) {
        memcpy(&response, box.delivery.message.data, sizeof response);
    }
    ipc_release(&box);
    return response.result;
}

/* SSH の PTY、ソケット、リダイレクト先を Linux の FD 表で解決する。 */
static long guest_io(long op, int fd, long arg, uintptr_t data)
{
    registers call = {.rax = op, .rdi = fd, .rsi = arg, .rdx = data};
    return dispatch(&call);
}

static int write_output(int fd, unsigned char *bytes, size_t size)
{
    while (size) {
        long written = guest_io(SYS_write, fd, (long)bytes, size);
        if (written <= 0) {
            return written < 0 ? written : -EIO;
        }
        bytes += written;
        size -= written;
    }
    return 0;
}

static int pipe_io(int fd, bool write, unsigned char *bytes, size_t size)
{
    struct pacha_range range = {(uintptr_t)bytes, size};
    struct pacha_list list = {(uintptr_t)&range, 1};
    long n = write ? pacha_sys_io_write(fd, list) : pacha_sys_io_read(fd, list);
    if (n == PACHA_AGAIN) return -EAGAIN;
    if (n == PACHA_CLOSED) return 0;
    return n < 0 ? -EIO : n;
}

static int watch_fd(int set, int fd, unsigned conditions)
{
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD, .fd = fd, .conditions = conditions,
        .flags = PACHA_EDGE,
    };
    return pacha_sys_wait_control(set, add) ? -EIO : 0;
}

/* 端末では master が双方向。パイプでは標準入出力と標準エラーを分ける。
 * 入力端だけは EOF を伝えるため、返信の一括解放より前に閉じる。 */
struct console {
    int output;
    int input;
    int diagnostic;
    int job;
    bool terminal;
    bool eof;
    unsigned char pending[256];
    size_t first;
    size_t last;
};

static int pump_output(int *source, int target, bool terminal)
{
    if (*source < 0) {
        return 0;
    }

    unsigned char data[1024];
    int n;
    if (terminal) {
        uint64_t bits;
        ipc_take(*source, UINT64_MAX, 0, &bits);
        n = term_io(*source, TERM_READ, data, sizeof data);
    } else {
        n = pipe_io(*source, false, data, sizeof data);
    }
    if (n == -EAGAIN) {
        return 0;
    }
    if (n <= 0) {
        *source = -1;
        return 0;
    }

    int error = write_output(target, data, n);
    return error ? error : n;
}

static void close_input(struct console *io)
{
    io->eof = true;
    if (!io->terminal && io->input >= 0) {
        pacha_sys_fd_close(io->input);
        io->input = -1;
    }
}

static bool pump_input(struct console *io)
{
    if (io->eof) {
        return false;
    }
    if (io->first == io->last) {
        int events = sample(description_for(0), 0, POLLIN);
        if (!(events & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            return false;
        }
        long n = guest_io(SYS_read, 0, (long)io->pending, sizeof io->pending);
        if (n == -EAGAIN) {
            return false;
        }
        if (n <= 0) {
            close_input(io);
            return false;
        }
        io->first = 0;
        io->last = n;
    }

    unsigned char *data = io->pending + io->first;
    size_t size = io->last - io->first;
    int n = io->terminal ? term_io(io->input, TERM_WRITE, data, size)
                         : pipe_io(io->input, true, data, size);
    if (n <= 0) {
        if (n != -EAGAIN) {
            close_input(io);
        }
        return false;
    }
    io->first += n;
    return true;
}

/* 終了を確認した後にも未読の出力を回収する。どちらかの方向が
 * 詰まっていても、反対方向と標準エラーの処理は続ける。 */
static int exchange(int set, struct console *io)
{
    for (;;) {
        job_clear();
        bool exited = io_ready(io->job, PACHA_EXITED);
        int output = pump_output(&io->output, 1, io->terminal);
        if (output < 0) {
            return output;
        }
        int diagnostic = pump_output(&io->diagnostic, 2, false);
        if (diagnostic < 0) {
            return diagnostic;
        }
        if (exited) {
            if (output || diagnostic) {
                continue;
            }
            struct pacha_job_info state;
            return pacha_sys_job_query(io->job, &state) ? -EIO : state.reason;
        }
        if (job_interrupted()) {
            return -EINTR;
        }
        if (pump_input(io) || output || diagnostic) {
            continue;
        }

        struct pacha_event event;
        runtime_unlock();
        int rc = pacha_sys_wait_next(set, (struct pacha_value){PACHA_FOREVER}, &event, 1);
        runtime_lock();
        if (rc < 0 && rc != PACHA_AGAIN) {
            return -EIO;
        }
    }
}

static int watch_console(int set, const struct console *io)
{
    unsigned read = PACHA_READABLE | PACHA_PEER_CLOSED;
    int error = watch_fd(set, io->job, PACHA_EXITED);
    if (!error) {
        error = watch_fd(set, io->output, read);
    }
    if (!error && !io->terminal) {
        error = watch_fd(set, io->diagnostic, read);
    }
    if (!error && !io->terminal) {
        error = watch_fd(set, io->input, PACHA_WRITABLE | PACHA_PEER_CLOSED);
    }
    if (!error) {
        error = attach(set, description_for(0), 0, POLLIN, PACHA_EDGE);
    }
    return error;
}

/* 外側の端末では行編集やシグナルを二重に処理しない。 */
static int raw_terminal(int master, const struct termios *saved)
{
    struct winsize size;
    if (!guest_io(SYS_ioctl, 0, TIOCGWINSZ, (uintptr_t)&size)) {
        term_ioctl(master, TIOCSWINSZ, &size);
    }
    struct termios raw = *saved;
    raw.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= ~OPOST;
    raw.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag = (raw.c_cflag & ~(CSIZE | PARENB)) | CS8;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    return guest_io(SYS_ioctl, 0, TCSETS, (uintptr_t)&raw);
}

static int foreground(struct ipc_inbox *box, const struct termios *saved)
{
    const struct pacha_message *m = &box->delivery.message;
    bool terminal = m->count == 2;
    if ((terminal && !saved) || (!terminal && m->count != 4)) {
        return -EPROTO;
    }
    int set = subscription(job_port());
    if (set < 0) {
        return set;
    }
    struct console io = {
        .terminal = terminal,
        .output = m->fd[0],
        .input = terminal ? (int)m->fd[0] : ipc_detach(box, 1),
        .diagnostic = terminal ? -1 : (int)m->fd[2],
        .job = m->fd[m->count - 1],
    };
    int error = watch_console(set, &io);
    if (!error && terminal) {
        error = raw_terminal(io.output, saved);
    }
    if (!error) {
        error = exchange(set, &io);
        if (terminal) {
            guest_io(SYS_ioctl, 0, TCSETS, (uintptr_t)saved);
        }
    }
    close_input(&io);
    pacha_sys_fd_close(set);
    return error;
}

static int execute(int memory, size_t bytes)
{
    struct pacha_pair pair;
    if (reserve_handles(8) ||
        ipc_pair(1, CAP_RESULT_GRANT, PACHA_R_RECV | PACHA_R_WAIT, &pair)) {
        return -EMFILE;
    }
    struct termios saved = {0};
    bool plain = guest_io(SYS_ioctl, 0, TCGETS, (uintptr_t)&saved) != 0;
    /* 最後の送信端を閉じると未受信の返信も破棄される。
     * sessiond が返信直後に閉じてもよいよう、受信まで手元にも残す。 */
    int error = submit(memory, bytes, pair.first, plain);
    if (!error) {
        struct ipc_inbox box = IPC_INBOX_INIT;
        struct cap_answer answer;
        struct pacha_receive limit = {sizeof answer, PACHA_IPC_FDS, PACHA_FOREVER};
        runtime_unlock();
        int rc = ipc_receive(pair.second, limit, &box);
        runtime_lock();
        if (rc || box.delivery.message.size != sizeof answer) {
            error = -EIO;
        } else {
            memcpy(&answer, box.delivery.message.data, sizeof answer);
            error = answer.status;
            if (!error && box.delivery.message.count) {
                error = foreground(&box, plain ? NULL : &saved);
            }
        }
        ipc_release(&box);
    }
    pacha_sys_fd_close(pair.first);
    pacha_sys_fd_close(pair.second);
    return error;
}

long capsule_command(void *data, size_t size)
{
    if (!launch_info()->control) {
        return -EPERM;
    }
    if (!data || size < sizeof(struct cap_plan) || size > CAP_MAX_BYTES) {
        return -EINVAL;
    }
    size_t bytes = (size + 4095) & ~(size_t)4095;
    struct pacha_alloc alloc = {{-1, 0, CAP_BUFFER_GRANT}, bytes};
    int fd = pacha_sys_memory_create(alloc);
    if (fd < 0) {
        return -ENOMEM;
    }

    struct cap_plan *plan = cap_map(fd, bytes);
    int rc = -ENOMEM;
    if (plan) {
        memcpy(plan, data, size);
        struct open_file copy = {.fd = -1};
        plan->ticket = (struct file_ticket){0};
        rc = plan->guest_fd ? offer(plan, &copy) : 0;
        if (!rc) {
            rc = execute(fd, bytes);
        }
        if (copy.fd >= 0) {
            file_close(&copy);
        }
        memcpy(((struct cap_plan *)data)->output, plan->output, sizeof plan->output);
        kobox_clear_key(&plan->outlet);
        cap_unmap(plan, bytes);
    }
    pacha_sys_fd_close(fd);
    return rc;
}
