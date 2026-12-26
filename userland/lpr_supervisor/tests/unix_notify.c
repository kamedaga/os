/* リポジトリ直下から native SDK を生成後に実行する。
 * clang -I.artifacts/phase3-root/sdk/include -Imusl/pachaos/include \
 *   -fsanitize=address,undefined userland/lpr_supervisor/tests/unix_notify.c -o /tmp/unix_notify
 */
#include "../src/unix.c"
#include <assert.h>
#include <stdio.h>

static struct jobs jobs;
static struct unix_window window;
static struct unix_result result;
static int notifications, last_pid;
static unsigned notified;
static int getattr_checks;
static struct lprs_names names;

void jobs_sync_names(struct jobs *j)
{
    assert(j == &jobs);
    uint64_t lengths[2] = {0};
    uint64_t bloom[8] = {0};
    unix_path_lengths(j->sockets, lengths);
    unix_path_bloom(j->sockets, bloom);
    __atomic_store_n(&names.path_bloom_seq, names.path_bloom_seq + 1, __ATOMIC_RELEASE);
    memcpy(names.path_lengths, lengths, sizeof lengths);
    memcpy(names.path_bloom, bloom, sizeof bloom);
    names.named_active = !!(lengths[0] | lengths[1]);
    __atomic_store_n(&names.path_bloom_seq, names.path_bloom_seq + 1, __ATOMIC_RELEASE);
}

void jobs_wake_unix(struct jobs *j, int pid)
{
    assert(j == &jobs);
    assert(pid >= 0 && pid <= 3);
    notified |= 1u << pid;
    ++notifications;
    last_pid = pid;
}

int ipc_message(struct pacha_message *message, const void *data, size_t n)
{
    assert(n == sizeof result);
    memcpy(message->data, data, n);
    return 0;
}

int ipc_reply(struct ipc_inbox *box, const struct pacha_message *reply)
{
    (void)box;
    memcpy(&result, reply->data, sizeof result);
    return 0;
}

int policy_check(const char *a, const char *b, const char *c, const char *d)
{
    (void)a; (void)b; (void)c;
    if (!strcmp(d, "getattr")) {
        ++getattr_checks;
        return -EACCES;
    }
    return 0;
}

static int request(int pid, struct unix_request q)
{
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct file_credentials ids = {0};
    q.op = LPRS_UNIX;
    memcpy(box.delivery.message.data, &q, sizeof q);
    notifications = 0;
    notified = 0;
    last_pid = -1;
    unix_request(&jobs, pid, &ids, 0, &box);
    return result.result;
}

static int call(int pid, int op, int id, int arg, int length)
{
    return request(pid, (struct unix_request){.cmd = op, .id = id, .arg = arg, .length = length});
}

static void check_poll(int owned_id, int foreign_id)
{
    _Static_assert(sizeof(struct unix_request) == 40 && sizeof(struct unix_result) == 64,
                   "UNIX IPC layout");
    int netlink = call(1, U_NETLINK, LPRS_ROUTE, SOCK_RAW, 0);
    assert(netlink > 0);
    assert(call(1, U_EVENTS, netlink, 0, 0) == -EACCES);
    int ready = call(1, U_EVENTS, owned_id, 0, 0);
    assert(ready == POLLOUT);
    struct unix_request q = {.cmd = U_POLL};
    assert(request(1, q) == -EINVAL);
    q.poll_ids[0] = owned_id;
    q.poll_ids[1] = foreign_id;
    q.poll_ids[2] = netlink;
    assert(request(1, q) == 3 && !notifications);
    assert(result.revents[0] == ready && result.revents[1] == POLLERR);
    assert(result.revents[2] == POLLERR && getattr_checks == 2);
    for (int i = 3; i < UNIX_POLL_MAX; ++i) q.poll_ids[i] = owned_id;
    assert(request(1, q) == UNIX_POLL_MAX && !notifications);
    for (int i = 3; i < UNIX_POLL_MAX; ++i) assert(result.revents[i] == ready);
    assert(!call(1, U_CLOSE, netlink, 0, 0));
}

static void check_names(void)
{
    struct lprs_names old = {.named_active = 1};
    assert(lprs_possible_length(&old, 64));
    assert(!lprs_possible_length(&names, 64));
    int ids[3];
    const int lengths[] = {8, 8, 108};
    for (int i = 0; i < 3; ++i) {
        ids[i] = call(1, U_NEW, 0, SOCK_DGRAM, 0);
        assert(ids[i] > 0);
        memset(window.address, 'a' + i, lengths[i]);
        window.address[0] = '/';
        window.address[lengths[i] - 1] = 0;
        struct unix_request q = {.cmd = U_BIND, .id = ids[i], .addrlen = lengths[i]};
        assert(!request(1, q));
        assert(lprs_possible_length(&names, lengths[i]));
        assert(!lprs_possible_length(&names, lengths[i] - 1));
        assert(lprs_possible_path(&names, window.address, (size_t)lengths[i] - 1));
        char miss[108];
        memset(miss, 'z', lengths[i]);
        miss[0] = '/';
        miss[lengths[i] - 1] = 0;
        assert(!lprs_possible_path(&names, miss, (size_t)lengths[i] - 1));
    }
    for (int i = 0; i < 3; ++i) {
        assert(!call(1, U_CLOSE, ids[i], 0, 0));
        assert(lprs_possible_length(&names, lengths[i]));
        memset(window.address, 'a' + i, lengths[i]);
        window.address[0] = '/';
        window.address[lengths[i] - 1] = 0;
        assert(!request(1, (struct unix_request){.cmd = U_UNLINK, .addrlen = lengths[i]}));
        assert(lprs_possible_length(&names, 8) == (i == 0));
    }
    assert(!names.named_active);
}

static void stage_socket(struct unix_table *table, int id)
{
    struct right *right = calloc(1, sizeof *right);
    assert(right);
    right->refs = 1;
    right->socket = lookup(table, id);
    for (int i = 0; i < UNIX_RIGHT_CAPS; ++i) right->fd[i] = -1;
    client(table, 1, false)->sending = right;
}

static void check_queued_close(struct unix_table *table)
{
    int a = call(1, U_PAIR, 0, SOCK_STREAM, 0);
    int b = result.other;
    int writer = call(1, U_PAIR, 0, SOCK_STREAM, 0);
    int reader = result.other;
    assert(a > 0 && writer > 0);
    stage_socket(table, a);
    assert(call(1, U_SEND, writer, 0, 1) == 1);
    assert(!call(1, U_CLOSE, a, 0, 0) && last_pid == 1);
    assert(!(call(1, U_EVENTS, b, 0, 0) & POLLHUP));

    /* 未受信の SCM_RIGHTS も同時に回収され、両方の相手に HUP が必要。
     * PID 1 が両方を保持しているので全体通知(PID 0)ではなく PID 1 を 1 回だけ起こす。 */
    assert(!call(1, U_CLOSE, reader, 0, 0) && notifications == 1 && last_pid == 1);
    assert(call(1, U_EVENTS, b, 0, 0) & POLLHUP);
    assert(call(1, U_EVENTS, writer, 0, 0) & POLLHUP);
    assert(!call(1, U_CLOSE, b, 0, 0));
    assert(!call(1, U_CLOSE, writer, 0, 0));
}

static int abstract_call(int pid, int cmd, int id, char name)
{
    window.address[0] = 0;
    window.address[1] = name;
    return request(pid, (struct unix_request){.cmd = cmd, .id = id, .addrlen = 2});
}

static void check_listener(int type)
{
    int server = call(1, U_NEW, 0, type, 0);
    int first = call(2, U_NEW, 0, type, 0);
    int second = call(3, U_NEW, 0, type, 0);
    assert(server > 0 && first > 0 && second > 0);
    assert(!abstract_call(1, U_BIND, server, 's'));
    assert(!call(1, U_LISTEN, server, 0, 0));
    assert(call(1, U_ACCEPT, server, 0, 0) == -EAGAIN);
    assert(!abstract_call(2, U_CONNECT, first, 's'));
    assert(notifications == 1 && last_pid == 1);
    assert(call(1, U_EVENTS, server, 0, 0) & POLLIN);

    /* backlog が満杯。繰り返した接続要求も空き通知は一度だけ。 */
    assert(abstract_call(3, U_CONNECT, second, 's') == -EAGAIN);
    assert(abstract_call(3, U_CONNECT, second, 's') == -EAGAIN);
    int child = call(1, U_ACCEPT, server, 0, 0);
    assert(child > 0 && notifications == 1 && last_pid == 3);
    assert(!abstract_call(3, U_CONNECT, second, 's'));
    assert(notifications == 1 && last_pid == 1);
    assert(!call(1, U_CLOSE, child, 0, 0));
    assert(!call(2, U_CLOSE, first, 0, 0));

    int a = call(2, U_NEW, 0, type, 0);
    int b = call(3, U_NEW, 0, type, 0);
    assert(abstract_call(2, U_CONNECT, a, 's') == -EAGAIN);
    assert(abstract_call(3, U_CONNECT, b, 's') == -EAGAIN);
    assert(!call(1, U_LISTEN, server, 1, 0));
    assert(notifications == 2 && notified == ((1u << 2) | (1u << 3)));
    assert(!abstract_call(2, U_CONNECT, a, 's') && !notifications);
    /* PID 3 は接続待ちだけを残し、接続済みの相手への HUP と区別する。 */
    assert(!call(3, U_CLOSE, second, 0, 0));
    assert(abstract_call(3, U_CONNECT, b, 's') == -EAGAIN);
    assert(!call(1, U_CLOSE, server, 0, 0));
    assert(notified & (1u | (1u << 3)));
    assert(abstract_call(3, U_CONNECT, b, 's') == -ECONNREFUSED);
    assert(!call(2, U_CLOSE, a, 0, 0));
    assert(!call(3, U_CLOSE, b, 0, 0));
}

static void check_waiter_overflow(void)
{
    int server = call(1, U_NEW, 0, SOCK_STREAM, 0);
    int first = call(2, U_NEW, 0, SOCK_STREAM, 0);
    assert(!abstract_call(1, U_BIND, server, 'o'));
    assert(!call(1, U_LISTEN, server, 0, 0));
    assert(!abstract_call(2, U_CONNECT, first, 'o'));
    int pending[WAKE_MAX + 1];
    for (int i = 0; i <= WAKE_MAX; ++i) {
        pending[i] = call(3, U_NEW, 0, SOCK_STREAM, 0);
        assert(abstract_call(3, U_CONNECT, pending[i], 'o') == -EAGAIN);
    }
    int child = call(1, U_ACCEPT, server, 0, 0);
    assert(child > 0 && notifications == 1 && last_pid == 0);
    /* 次の空き通知は再び待機者だけに届く。 */
    assert(!abstract_call(3, U_CONNECT, pending[0], 'o'));
    assert(abstract_call(3, U_CONNECT, pending[1], 'o') == -EAGAIN);
    int next = call(1, U_ACCEPT, server, 0, 0);
    assert(next > 0 && notifications == 1 && last_pid == 3);
    for (int i = 0; i <= WAKE_MAX; ++i) assert(!call(3, U_CLOSE, pending[i], 0, 0));
    assert(!call(2, U_CLOSE, first, 0, 0));
    assert(!call(1, U_CLOSE, child, 0, 0));
    assert(!call(1, U_CLOSE, next, 0, 0));
    assert(!call(1, U_CLOSE, server, 0, 0));
}

static void check_datagram_poll(void)
{
    int receiver = call(1, U_NEW, 0, SOCK_DGRAM, 0);
    int sender = call(2, U_NEW, 0, SOCK_DGRAM, 0);
    assert(!abstract_call(1, U_BIND, receiver, 'd'));
    assert(!abstract_call(2, U_CONNECT, sender, 'd'));
    for (int i = 0; i < 256; ++i) assert(call(2, U_SEND, sender, 0, 1) == 1);
    /* EAGAIN を経ずに poll だけで待つ。一方向の接続なので受信側に peer はない。 */
    struct unix_request q = {.cmd = U_POLL, .poll_ids = {sender}};
    assert(request(2, q) == 1 && !(result.revents[0] & POLLOUT));
    assert(call(1, U_RECV, receiver, MSG_PEEK, 1) == 1 && !notifications);
    assert(call(1, U_RECV, receiver, 0, 1) == 1);
    assert(notifications == 1 && last_pid == 2);
    assert(request(2, q) == 1 && (result.revents[0] & POLLOUT));
    assert(call(2, U_SEND, sender, 0, 1) == 1);
    assert(call(2, U_SEND, sender, 0, 1) == -EAGAIN);
    assert(call(1, U_RECV, receiver, 0, 1) == 1);
    assert(notifications == 1 && last_pid == 2);
    assert(call(1, U_RECV, receiver, 0, 1) == 1 && !notifications);
    assert(!call(2, U_CLOSE, sender, 0, 0));
    assert(!call(1, U_CLOSE, receiver, 0, 0));
}

int main(void)
{
    struct unix_table table = {0};
    jobs.sockets = &table;
    client(&table, 1, true)->window = &window;
    check_names();
    check_queued_close(&table);
    int s = call(1, U_NEW, 0, SOCK_STREAM, 0);
    assert(s > 0 && !call(1, U_CLOSE, s, 0, 0) && last_pid == 1);

    int a = call(1, U_PAIR, 0, SOCK_STREAM, 0);
    int b = result.other;
    /* fork 先で片方ずつ閉じても、相手側の接続は続いている。 */
    assert(a > 0 && b > 0 && !unix_inherit(&table, 1, 2));
    client(&table, 2, false)->window = &window;
    assert(!call(1, U_CLOSE, b, 0, 0) && last_pid == 1);
    assert(!call(2, U_CLOSE, a, 0, 0) && last_pid == 2);
    check_poll(a, b);

    assert(call(1, U_SEND, a, 0, 1) == 1 && last_pid == 2);
    assert(call(2, U_RECV, b, 0, 1) == 1 && !notifications);
    assert(call(1, U_SEND, a, 0, UNIX_BYTES) == UNIX_BYTES);
    assert(call(1, U_SEND, a, 0, 1) == -EAGAIN);
    assert(call(2, U_RECV, b, MSG_PEEK, 1) == 1 && !notifications);
    assert(call(2, U_RECV, b, 0, 1) == 1 && last_pid == 1);
    assert(call(1, U_SEND, a, 0, 2) == 1);
    assert(call(2, U_RECV, b, 0, UNIX_BYTES) == UNIX_BYTES && last_pid == 1);

    /* 先頭を途中まで読んでもパケット数の上限には空きがない。 */
    for (int i = 0; i < 256; ++i) assert(call(1, U_SEND, a, 0, 2) == 2);
    assert(call(1, U_SEND, a, 0, 1) == -EAGAIN);
    assert(call(2, U_RECV, b, 0, 1) == 1 && !notifications);
    assert(call(2, U_RECV, b, 0, 1) == 1 && last_pid == 1);
    assert(call(1, U_SEND, a, 0, 1) == 1);
    /* a の全保持者と b を閉じた本人だけに通知する。全体通知は PID 0。 */
    assert(!unix_inherit(&table, 1, 3));
    client(&table, 3, false)->window = &window;
    assert(!call(2, U_CLOSE, b, 0, 0));
    assert(notifications == 3 && notified == ((1u << 1) | (1u << 2) | (1u << 3)));
    assert(call(3, U_EVENTS, a, 0, 0) & POLLHUP);
    client(&table, 3, false)->window = NULL;
    assert(!unix_exit(&table, 3));
    assert(call(1, U_EVENTS, a, 0, 0) & POLLHUP);
    assert(!call(1, U_CLOSE, a, 0, 0));

    /* 同一プロセスが両端を持つ場合は重複させず、無関係な PID 2 も起こさない。 */
    a = call(1, U_PAIR, 0, SOCK_STREAM, 0);
    b = result.other;
    assert(!call(1, U_CLOSE, a, 0, 0));
    assert(notifications == 1 && last_pid == 1);
    assert(call(1, U_EVENTS, b, 0, 0) & POLLHUP);
    assert(!call(1, U_CLOSE, b, 0, 0));

    a = call(1, U_PAIR, 0, SOCK_DGRAM, 0);
    b = result.other;
    assert(call(1, U_SEND, a, 0, 2) == 2 && notifications == 1 && last_pid == 1);
    /* 空でないキューへの追加送信は読み取り待ちを起こさない。 */
    assert(call(1, U_SEND, a, 0, 2) == 2 && !notifications);
    /* 送信待ちのないデータグラムの受信は全体通知しない。 */
    assert(call(1, U_RECV, b, 0, 1) == 1 && !notifications);
    assert(!call(1, U_CONNECT, a, 0, 0) && !notifications);
    assert(!call(1, U_CLOSE, a, 0, 0) && last_pid == 0);
    assert(!call(1, U_CLOSE, b, 0, 0));

    /* SCM_RIGHTS で預けた参照は close を越えて残り、破棄時に HUP が届く。 */
    a = call(1, U_PAIR, 0, SOCK_STREAM, 0);
    b = result.other;
    stage_socket(&table, a);
    assert(!call(1, U_CLOSE, a, 0, 0) && last_pid == 1);
    assert(!(call(1, U_EVENTS, b, 0, 0) & POLLHUP));
    assert(!call(1, U_DISCARD, 0, 0, 0) && notifications == 1 && last_pid == 1);
    assert(call(1, U_EVENTS, b, 0, 0) & POLLHUP);
    assert(!call(1, U_CLOSE, b, 0, 0));

    /* MSG_WAITALL 待機中は非空キューへの追加送信でも起こす。 */
    a = call(1, U_PAIR, 0, SOCK_STREAM, 0);
    b = result.other;
    assert(call(1, U_SEND, a, 0, 1) == 1 && notifications == 1 && last_pid == 1);
    assert(call(1, U_RECV, b, MSG_WAITALL, 2) == -EAGAIN && !notifications);
    assert(call(1, U_SEND, a, 0, 1) == 1 && notifications == 1 && last_pid == 1);
    assert(call(1, U_RECV, b, MSG_WAITALL, 2) == 2 && !notifications);
    assert(!call(1, U_CLOSE, a, 0, 0));
    assert(!call(1, U_CLOSE, b, 0, 0));

    a = call(1, U_PAIR, 0, SOCK_STREAM, 0);
    b = result.other;
    assert(!unix_inherit(&table, 1, 3));
    assert(!unix_exit(&table, 3));
    assert(!unix_inherit(&table, 1, 3));
    assert(!call(1, U_CLOSE, a, 0, 0) && last_pid == 1);
    assert(unix_exit(&table, 3));
    assert(call(1, U_EVENTS, b, 0, 0) & POLLHUP);
    assert(!call(1, U_CLOSE, b, 0, 0));

    client(&table, 3, true)->window = &window;
    check_listener(SOCK_STREAM);
    check_listener(SOCK_SEQPACKET);
    check_waiter_overflow();
    check_datagram_poll();
    client(&table, 3, false)->window = NULL;
    assert(!unix_exit(&table, 3));
    client(&table, 1, false)->window = NULL;
    client(&table, 2, false)->window = NULL;
    assert(!unix_exit(&table, 1));
    assert(!unix_exit(&table, 2));
    assert(!table.sockets && !table.clients);
    puts("UNIX notifications PASS");
}

#pragma GCC diagnostic ignored "-Wunused-parameter"
bool may_use_capability(const struct file_credentials *ids, unsigned cap) { assert(cap == LC_FOWNER); return false; }
bool can_open(const struct file_credentials *ids, unsigned uid, unsigned gid, int mode, int flags) { abort(); }
int ipc_attach(struct pacha_message *m, int fd, uint64_t rights) { abort(); }
int ipc_detach(struct ipc_inbox *b, unsigned i) { abort(); }
int64_t pacha_sys_fd_close(int fd) { abort(); }
int64_t pacha_sys_memory_create(struct pacha_alloc a) { abort(); }
int64_t pacha_sys_memory_map(int fd, struct pacha_list l, struct pacha_value *a, size_t n) { abort(); }
int64_t pacha_sys_memory_unmap(int fd, struct pacha_range r) { abort(); }
