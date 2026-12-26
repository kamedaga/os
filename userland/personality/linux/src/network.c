#define _GNU_SOURCE
#include "descriptors.h"
#include "../../../filed/include/filed/wire.h"
#include <fcntl.h>
#include <net/if.h>
#include <signal.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>

/* 実行ロックを解放する待機の前後で窓の内容を引き継がない。
 * 子プロセスとはソケットの記述だけを共有する。 */
static struct kobox_net_message *window;
static int memory = -1;

void network_after_fork(void)
{
    if (window) {
        file_unmap_window(window, NET_WINDOW);
        pacha_sys_fd_close(memory);
        window = NULL;
        memory = -1;
    }
}

static int prepare(void)
{
    if (window) {
        return 0;
    }
    if (reserve_handles(4)) {
        return -EMFILE;
    }

    struct pacha_alloc create = {{-1, 0, NET_MEMORY}, NET_WINDOW};
    memory = pacha_sys_memory_create(create);
    if (memory < 0) {
        return -ENOMEM;
    }
    window = (void *)file_map_window(memory, NET_WINDOW);
    if (!window) {
        pacha_sys_fd_close(memory);
        memory = -1;
        return -ENOMEM;
    }
    return 0;
}

static void begin(int operation)
{
    memset(window, 0, offsetof(struct kobox_net_message, data));
    window->operation = operation;
}

static int exchange(struct description *s, struct net_reply *reply, int *handle)
{
    struct net_request query = {.op = LPRS_NET, .method = NET_SOCKET};
    if (s) {
        query.key = s->state->socket_key;
    }

    struct pacha_message msg;
    ipc_message(&msg, &query, sizeof query);
    ipc_attach(&msg, memory, NET_MEMORY);

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof *reply, handle ? 1 : 0, PACHA_FOREVER};
    int error = ipc_call(job_port(), &msg, limit, &box);
    const struct pacha_message *response = &box.delivery.message;
    if (error || response->size != sizeof *reply) {
        ipc_release(&box);
        return -ENETDOWN;
    }
    memcpy(reply, response->data, sizeof *reply);
    if (handle && reply->result >= 0) {
        if (response->count != 1 || response->rights[0] != NET_NOTICE) {
            ipc_release(&box);
            return -EPROTO;
        }
        *handle = ipc_detach(&box, 0);
    }
    ipc_release(&box);
    return reply->result;
}

int network_resolver(uint8_t dns[4])
{
    struct net_request query = {.op = LPRS_NET, .method = NET_RESOLVER};
    struct net_reply reply;
    struct pacha_message msg;
    ipc_message(&msg, &query, sizeof query);

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof reply, 0, PACHA_FOREVER};
    int error = ipc_call(job_port(), &msg, limit, &box);
    if (error || box.delivery.message.size != sizeof reply) {
        ipc_release(&box);
        return -ENETDOWN;
    }
    memcpy(&reply, box.delivery.message.data, sizeof reply);
    ipc_release(&box);
    memcpy(dns, &reply.dns, sizeof reply.dns);
    return reply.result;
}

static int submit(struct description *s)
{
    struct net_reply reply;
    return exchange(s, &reply, NULL);
}

static int install(struct description *listener, enum kind kind, int type, int flags)
{
    int handle = -1;
    struct net_reply reply;
    int error = exchange(listener, &reply, &handle);
    if (error) {
        return error;
    }

    int fd = install_stream(kind, handle, O_RDWR | flags);
    if (fd >= 0) {
        struct shared_state *state = description_for(fd)->state;
        state->socket_key = reply.key;
        state->socket_type = type;
    }
    return fd;
}

int tunnel_open(int flags)
{
    if (!launch_info()->network) {
        return -ENODEV;
    }
    if ((flags & O_ACCMODE) != O_RDWR) {
        return -EINVAL;
    }
    int error = prepare();
    if (error) {
        return error;
    }
    begin(KN_TUN_OPEN);
    return install(NULL, NETWORK_TUN, 0, flags & (O_CLOEXEC | O_NONBLOCK));
}

long network_open(registers *r)
{
    switch (r->rdi) {
    case AF_INET:
    case AF_INET6:
    case AF_NETLINK:
    case AF_PACKET:
        break;
    default:
        return -EAFNOSUPPORT;
    }
    if (!launch_info()->network) {
        return -EAFNOSUPPORT;
    }
    int error = prepare();
    if (error) {
        return error;
    }

    int flags = r->rsi & (SOCK_CLOEXEC | SOCK_NONBLOCK);
    begin(KN_OPEN);
    window->domain = r->rdi;
    window->protocol = r->rdx;
    window->type = r->rsi & ~flags;
    return install(NULL, NETWORK_SOCKET, window->type, flags);
}

int network_events(struct description *s, unsigned events)
{
    if (prepare()) {
        return POLLERR;
    }

    /* 先にヒントを消してから Linux の状態を読む。検査中の変化は
     * 新たな通知として残り、次の待機が取りこぼさない。 */
    uint64_t bits;
    ipc_take(s->handle, 1, 0, &bits);
    begin(KN_POLL);
    int ready = submit(s);
    return ready < 0 ? POLLERR : ready & (events | POLLERR | POLLHUP);
}

static int wait_for(struct description *s, int writing, int flags, uint64_t deadline)
{
    if ((flags & MSG_DONTWAIT) || (s->state->flags & O_NONBLOCK)) {
        return -EAGAIN;
    }
    return wait_stream_until(s, writing, deadline);
}

static int input_address(const void *address, socklen_t length)
{
    if (length > sizeof window->address) {
        return -EINVAL;
    }
    if (length) {
        if (!address) {
            return -EFAULT;
        }
        memcpy(window->address, address, length);
    }
    window->address_len = length;
    return 0;
}

static void output_address(void *address, socklen_t *length)
{
    if (!address) {
        return;
    }
    unsigned used = window->address_len;
    if (used > sizeof window->address) {
        used = sizeof window->address;
    }
    memcpy(address, window->address, *length < used ? *length : used);
    *length = used;
}

static int name_or_accept(struct description *s, registers *r)
{
    void *address = (void *)r->rsi;
    socklen_t *length = (void *)r->rdx;
    int flags = r->rax == SYS_accept4 ? r->r10 : 0;
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) {
        return -EINVAL;
    }
    if (address && !length) {
        return -EFAULT;
    }

    int result;
    if (r->rax == SYS_getsockname || r->rax == SYS_getpeername) {
        begin(r->rax == SYS_getsockname ? KN_LOCAL : KN_PEER);
        window->address_len = sizeof window->address;
        result = submit(s);
    } else {
        for (;;) {
            begin(KN_ACCEPT);
            window->address_len = sizeof window->address;
            result = install(s, NETWORK_SOCKET, s->state->socket_type, flags);
            if (result != -EAGAIN) {
                break;
            }
            result = wait_for(s, 0, 0, PACHA_FOREVER);
            if (result) {
                return result;
            }
        }
    }
    if (result >= 0) {
        output_address(address, length);
    }
    return result;
}

static int option(struct description *s, int level, int name, void *data,
                  socklen_t *length, int setting)
{
    if (!length || (*length && !data)) {
        return -EFAULT;
    }
    begin(setting ? KN_SET : KN_GET);
    window->level = level;
    window->option = name;
    if (*length > sizeof window->data) {
        return -EINVAL;
    }
    window->length = *length;
    if (setting && *length) {
        memcpy(window->data, data, *length);
    }
    int error = submit(s);
    if (!error && !setting) {
        if ((unsigned)window->length > *length) {
            return -EPROTO;
        }
        *length = window->length;
        memcpy(data, window->data, *length);
    }
    return error;
}

static int bind_or_connect(struct description *s, registers *r)
{
    begin(r->rax == SYS_bind ? KN_BIND : KN_CONNECT);
    int error = input_address((void *)r->rsi, r->rdx);
    if (error) {
        return error;
    }
    error = submit(s);
    if (error != -EINPROGRESS || (s->state->flags & O_NONBLOCK)) {
        return error;
    }

    error = wait_stream(s, 1);
    if (error) {
        return error;
    }
    int status;
    socklen_t size = sizeof status;
    error = option(s, SOL_SOCKET, SO_ERROR, &status, &size, 0);
    return error ? error : -status;
}

static void copy_vectors(struct msghdr *msg, size_t size, int sending)
{
    unsigned char *data = window->data;
    for (int i = 0; size && i < msg->msg_iovlen; ++i) {
        struct iovec v = msg->msg_iov[i];
        size_t count = v.iov_len < size ? v.iov_len : size;
        if (sending) {
            memcpy(data, v.iov_base, count);
        } else {
            memcpy(v.iov_base, data, count);
        }
        data += count;
        size -= count;
    }
}

static int prepare_message(struct msghdr *msg, int flags, int sending, size_t length)
{
    begin(sending ? KN_SEND : KN_RECV);
    window->flags = flags;
    window->length = length;
    if (!sending) {
        window->address_len = msg->msg_name ? sizeof window->address : 0;
        window->control_len = msg->msg_controllen < sizeof window->control ?
                              msg->msg_controllen : sizeof window->control;
        return 0;
    }

    if (msg->msg_controllen > sizeof window->control) {
        return -EMSGSIZE;
    }
    if (msg->msg_controllen) {
        window->control_len = msg->msg_controllen;
        memcpy(window->control, msg->msg_control, msg->msg_controllen);
    }
    copy_vectors(msg, length, 1);
    return input_address(msg->msg_name, msg->msg_namelen);
}

long network_message(struct description *s, struct msghdr *msg, int flags, int sending,
                     uint64_t deadline)
{
    if (!msg || (msg->msg_iovlen && !msg->msg_iov) ||
        (msg->msg_controllen && !msg->msg_control)) {
        return -EFAULT;
    }
    if ((unsigned)msg->msg_iovlen > 1024) {
        return -EMSGSIZE;
    }
    size_t length = 0;
    for (int i = 0; i < msg->msg_iovlen; ++i) {
        struct iovec v = msg->msg_iov[i];
        if (v.iov_len && !v.iov_base) {
            return -EFAULT;
        }
        if (v.iov_len > sizeof window->data - length) {
            if (sending && s->state->socket_type != SOCK_STREAM) {
                return -EMSGSIZE;
            }
            length = sizeof window->data;
            break;
        }
        length += v.iov_len;
    }

    int result;
    for (;;) {
        result = prepare_message(msg, flags, sending, length);
        if (result) {
            return result;
        }
        result = submit(s);
        if (result != -EAGAIN) {
            break;
        }
        result = wait_for(s, sending, flags, deadline);
        if (result) {
            return result;
        }
    }

    if (result == -EPIPE && !(flags & MSG_NOSIGNAL)) {
        job_call(LPRS_KILL, process_id(), SIGPIPE);
    }
    if (result >= 0 && !sending) {
        copy_vectors(msg, (size_t)result < length ? (size_t)result : length, 0);
        output_address(msg->msg_name, &msg->msg_namelen);
        msg->msg_flags = window->flags;
        msg->msg_controllen = window->control_len;
        if (msg->msg_controllen) {
            memcpy(msg->msg_control, window->control, msg->msg_controllen);
        }
    }
    return result;
}

/* Linux の TUN ioctl はコマンド番号のサイズと実際の引数の型が異なる。
 * LPR ではポインタを渡さず、各コマンドが使う分だけコピーする。 */
#define TUNSETIFF _IOW('T', 202, int)
#define TUNGETFEATURES _IOR('T', 207, unsigned int)
#define TUNGETIFF _IOR('T', 210, unsigned int)

static int tunnel_ioctl(struct description *s, unsigned command, void *arg)
{
    size_t length;
    switch (command) {
    case TUNSETIFF:
    case TUNGETIFF:
    case SIOCGIFHWADDR:
        length = sizeof(struct ifreq);
        break;
    case TUNGETFEATURES:
        length = sizeof(unsigned int);
        break;
    default:
        return -ENOTTY;
    }

    begin(command == TUNSETIFF ? KN_TUN_ATTACH : KN_IOCTL);
    window->option = command;
    window->length = length;
    if (command == TUNSETIFF) {
        memcpy(window->data, arg, length);
    }
    int result = submit(s);
    if (!result) {
        memcpy(arg, window->data, length);
    }
    return result;
}

static int socket_ioctl(struct description *s, unsigned command, void *arg)
{
    if (!arg) {
        return -EFAULT;
    }
    if (command == FIONBIO) {
        s->state->flags = O_RDWR | (*(int *)arg ? O_NONBLOCK : 0);
        return 0;
    }

    if (s->kind == NETWORK_TUN) {
        return tunnel_ioctl(s, command, arg);
    }
    size_t length;
    switch (command) {
    case FIONREAD:
        length = sizeof(int);
        break;
    case SIOCGIFNAME:
    case SIOCGIFINDEX:
    case SIOCGIFHWADDR:
    case SIOCGIFADDR:
    case SIOCGIFMTU:
    case SIOCGIFTXQLEN:
    case SIOCGIFFLAGS:
    case SIOCSIFFLAGS:
        length = sizeof(struct ifreq);
        break;
    default:
        return -ENOTTY;
    }

    begin(KN_IOCTL);
    window->option = command;
    window->length = length;
    memcpy(window->data, arg, length);
    int result = submit(s);
    if (!result) {
        memcpy(arg, window->data, length);
    }
    return result;
}

/* musl の if_nametoindex は AF_UNIX の FD にも SIOCGIFINDEX を発行する。
 * UNIX ソケットの状態を使わない照会だけ、同じ名前空間の FD で処理する。 */
int network_interface(unsigned command, void *arg)
{
    if (command < SIOCGIFNAME || command > SIOCGIFTXQLEN || !launch_info()->network) {
        return -ENOTTY;
    }
    registers request = {.rdi = AF_INET, .rsi = SOCK_DGRAM};
    int fd = network_open(&request);
    if (fd < 0) {
        return fd;
    }
    int result = socket_ioctl(description_for(fd), command, arg);
    close_stream(fd);
    return result;
}

long network_call(struct description *s, registers *r)
{
    int error = prepare();
    if (error) {
        return error;
    }
    if (s->kind == NETWORK_TUN) {
        switch (r->rax) {
        case SYS_fcntl:
        case SYS_lseek:
        case SYS_ioctl:
        case SYS_read:
        case SYS_write:
        case SYS_readv:
        case SYS_writev:
            break;
        case SYS_fstat:
            if (!r->rsi) {
                return -EFAULT;
            }
            *(struct stat *)r->rsi = (struct stat){
                .st_mode = S_IFCHR | 0666, .st_rdev = 10 * 256 + 200, .st_nlink = 1,
            };
            return 0;
        default:
            return -ENOTSOCK;
        }
    }
    switch (r->rax) {
    case SYS_fcntl:
    case SYS_lseek:
        return stream_call(s, r);
    case SYS_fstat:
        if (!r->rsi) {
            return -EFAULT;
        }
        *(struct stat *)r->rsi = (struct stat){
            .st_mode = S_IFSOCK | 0777, .st_ino = s->state->socket_key.low, .st_nlink = 1,
        };
        return 0;
    case SYS_ioctl:
        return socket_ioctl(s, r->rsi, (void *)r->rdx);
    case SYS_bind:
    case SYS_connect:
        return bind_or_connect(s, r);
    case SYS_listen:
    case SYS_shutdown:
        begin(r->rax == SYS_listen ? KN_LISTEN : KN_SHUTDOWN);
        window->flags = r->rsi;
        return submit(s);
    case SYS_accept:
    case SYS_accept4:
    case SYS_getsockname:
    case SYS_getpeername:
        return name_or_accept(s, r);
    case SYS_setsockopt: {
        socklen_t size = r->r8;
        return option(s, r->rsi, r->rdx, (void *)r->r10, &size, 1);
    }
    case SYS_getsockopt:
        return option(s, r->rsi, r->rdx, (void *)r->r10, (void *)r->r8, 0);
    case SYS_sendmmsg:
    case SYS_recvmmsg:
        return socket_batch(s, r);
    case SYS_read:
    case SYS_write:
    case SYS_readv:
    case SYS_writev:
    case SYS_sendmsg:
    case SYS_recvmsg:
    case SYS_sendto:
    case SYS_recvfrom:
        return socket_transfer(s, r);
    default:
        return -EOPNOTSUPP;
    }
}
