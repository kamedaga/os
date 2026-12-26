#include "driver.h"
#include "lan.h"
#include "../../filed/include/filed/wire.h"
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static int events;
static uint64_t sequence;
struct resource *resources;

static int observe(int port, uint32_t conditions, uint64_t cookie)
{
    struct pacha_watch_control watch = {
        .operation = PACHA_WATCH_ADD,
        .fd = port,
        .conditions = conditions,
        .cookie = cookie,
    };
    return pacha_sys_wait_control(events, watch);
}

static void remove_resource(struct resource **link)
{
    struct resource *r = *link;
    *link = r->next;
    if (r->role == TUN_NOTICE) {
        tunnel_close(r);
    } else if (r->socket >= 0) {
        driver_command(KN_CLOSE, r->socket, r->space);
    } else {
        network_release(r);
    }
    pacha_sys_fd_close(r->port);
    free(r);
}

int publish_endpoint(struct resource initial, struct net_reply *reply)
{
    int socket = initial.socket;
    enum role role = initial.role;
    bool listener = socket < 0;
    uint64_t client = listener ? PACHA_R_CALL | PACHA_R_TRANSFER : NET_NOTICE;
    uint64_t server = PACHA_R_WAIT | (listener ? PACHA_R_RECV : PACHA_R_SEND);
    struct resource *r = calloc(1, sizeof *r);
    if (!r) {
        return -ENOMEM;
    }

    *r = initial;
    if (!listener || role == RESERVATION) {
        struct pacha_value bytes = {sizeof r->key};
        if (pacha_sys_system_random(bytes, &r->key, sizeof r->key) != sizeof r->key) {
            free(r);
            return -EIO;
        }
    }

    struct pacha_pair pair;
    if (ipc_pair(listener ? 16 : 1, server, client, &pair)) {
        free(r);
        return -ENFILE;
    }

    r->port = pair.first;
    r->cookie = ++sequence;
    unsigned conditions = PACHA_PEER_CLOSED;
    if (listener) {
        conditions |= PACHA_READABLE;
    }
    if (observe(r->port, conditions, r->cookie)) {
        pacha_sys_fd_close(pair.first);
        pacha_sys_fd_close(pair.second);
        free(r);
        return -ENOMEM;
    }

    reply->key = r->key;
    r->next = resources;
    resources = r;
    return pair.second;
}

static struct resource *lookup(int space, struct net_key key)
{
    for (struct resource *r = resources; r; r = r->next) {
        if (r->socket >= 0 && r->space == space &&
            r->key.high == key.high && r->key.low == key.low) {
            return r;
        }
    }
    return NULL;
}

static int identity(int memory)
{
    const struct file_credentials *ids = file_readonly_window(memory, 4096);
    if (!ids) {
        return -EFAULT;
    }

    struct kobox_net_identity *subject = &backend->subject;
    subject->uid = ids->user.effective;
    subject->gid = ids->group.effective;
    subject->effective = ids->caps.effective;
    memcpy(subject->context, ids->security.context, sizeof subject->context);
    memcpy(subject->sockcreate, ids->labels.sockcreate, sizeof subject->sockcreate);
    file_unmap_window((void *)ids, 4096);
    return subject->context[0] ? 0 : -EACCES;
}

static int perform(struct resource *access, struct net_key key, struct net_reply *reply, int *client)
{
    int space = access->space;
    struct kobox_net_message *m = &backend->message;
    int operation = m->operation;
    if (operation == KN_TUN_OPEN) {
        return tunnel_request(access, NULL, reply, client);
    }
    struct resource *stream = NULL;
    if (operation != KN_OPEN) {
        stream = lookup(space, key);
        if (!stream || stream->via != access->via) {
            return -EBADF;
        }
        if (stream->role == TUN_NOTICE) {
            return tunnel_request(access, stream, reply, client);
        }
    }
    if (operation < KN_OPEN || operation > KN_RECV || operation == KN_CLOSE) {
        return -EINVAL;
    }

    backend->space = space;
    if (stream) {
        backend->socket = stream->socket;
    }

    int result = driver_request();
    if (result < 0 || (operation != KN_OPEN && operation != KN_ACCEPT)) {
        return result;
    }

    struct resource notice = {
        .space = space,
        .socket = result,
        .role = SOCKET_NOTICE,
        .via = access->via,
    };
    *client = publish_endpoint(notice, reply);
    if (*client < 0) {
        driver_command(KN_CLOSE, result, space);
        return *client;
    }
    return 0;
}

static int dispatch(struct resource *endpoint, const struct pacha_message *msg, struct net_reply *reply,
                    int *client)
{
    struct net_request query;
    if (msg->size != sizeof query) {
        return -EINVAL;
    }
    memcpy(&query, msg->data, sizeof query);

    if (!msg->count) {
        return network_manage(endpoint, &query, reply, client);
    }
    if (endpoint->role == BOOT && query.method == NET_PROVISION && msg->count == 1) {
        return uplink_create(msg->fd[0], reply, client);
    }
    if (endpoint->role == PROVIDER && !endpoint->via) {
        return -ENOLINK;
    }
    if (endpoint->role != ACCESS && endpoint->role != PROVIDER) {
        return -EPERM;
    }
    int space = endpoint->space;
    if (query.method == NET_RESOLVER && msg->count == 1) {
        if (endpoint->resolver) {
            reply->dns = endpoint->resolver;
        } else {
            reply->dns = space ? gateway_dns(space) : lease_dns();
        }
        return 0;
    }
    if (query.method != NET_SOCKET || msg->count != 2) {
        return -EINVAL;
    }

    memset(backend, 0, sizeof *backend);
    int error = identity(msg->fd[1]);
    if (error) {
        return error;
    }

    /* VPN の外側には通常のソケットを使う。提供プロセスの特権で
     * 物理側の経路を書き換えたり、生パケットを取得したりはさせない。 */
    if (endpoint->role == PROVIDER) {
        backend->subject.effective = 0;
    }

    void *window = file_map_window(msg->fd[0], NET_WINDOW);
    if (!window) {
        return -EFAULT;
    }
    /* 資格情報と名前空間はクライアントの書き込み窓の外側に保持する。 */
    memcpy(&backend->message, window, sizeof backend->message);
    error = perform(endpoint, query.key, reply, client);
    if (error >= 0) {
        memcpy(window, &backend->message, sizeof backend->message);
    }
    file_unmap_window(window, NET_WINDOW);
    return error;
}

static void receive(struct resource *endpoint)
{
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, 0};
    struct ipc_inbox in = IPC_INBOX_INIT;
    if (ipc_receive(endpoint->port, limit, &in)) {
        return;
    }
    struct net_reply reply = {0};
    int client = -1;
    reply.result = dispatch(endpoint, &in.delivery.message, &reply, &client);

    struct pacha_message answer;
    ipc_message(&answer, &reply, sizeof reply);
    if (client >= 0) {
        bool socket_reply = in.delivery.message.count == 2;
        uint64_t rights = socket_reply ? NET_NOTICE : PACHA_R_CALL | PACHA_R_TRANSFER;
        ipc_attach(&answer, client, rights);
    }
    ipc_reply(&in, &answer);
    ipc_release(&in);
    if (client >= 0) {
        pacha_sys_fd_close(client);
    }
}

static int driver_changed(void)
{
    bool update = false;
    int capacity = sizeof backend->message.data / sizeof(int);
    int count;
    do {
        count = driver_command(KN_CHANGED, 0, 0);
        if (count < 0 || count > capacity) {
            return -EPROTO;
        }
        const int *sockets = (const int *)backend->message.data;
        for (int i = 0; i < count; ++i) {
            if (lease_owns(sockets[i])) {
                update = true;
                continue;
            }
            for (struct resource *r = resources; r; r = r->next) {
                if (r->socket == sockets[i]) {
                    ipc_notify(r->port, 1);
                    break;
                }
            }
        }
    } while (count == capacity);
    return update ? lease_update() : 0;
}

static int handle(struct pacha_event event)
{
    if (!event.cookie) {
        ph_ipc_notify_consume(driver_events);
        return driver_changed();
    }

    struct resource **link = &resources;
    while (*link && (*link)->cookie != event.cookie) {
        link = &(*link)->next;
    }
    struct resource *r = *link;
    if (!r) {
        return 0;
    }
    if (event.events & PACHA_PEER_CLOSED) {
        if (r->port == NET_LISTENER) {
            return 1;
        }
        remove_resource(link);
    } else if (r->socket < 0) {
        receive(r);
    }
    return 0;
}

static int run(void)
{
    int error = capsule_ready();
    while (!error) {
        struct pacha_event batch[PACHA_BATCH];
        struct pacha_value until = {lease_deadline()};
        uint64_t now;
        if (ph_ipc_now(&now)) {
            return -EIO;
        }
        if (now >= until.value) {
            error = lease_update();
            continue;
        }
        int count = pacha_sys_wait_next(events, until, batch, PACHA_BATCH);
        if (count == PACHA_TIMEOUT || count == PACHA_AGAIN) {
            error = lease_update();
            continue;
        }
        if (count < 0 || file_reserve_fds(PACHA_IPC_FDS + 4)) {
            return -EIO;
        }
        for (int i = 0; i < count && !error; ++i) {
            error = handle(batch[i]);
        }
    }
    return error == 1 ? 0 : error;
}

int network_serve(void)
{
    struct pacha_create create = {-1, 0, PACHA_R_CONTROL | PACHA_R_WAIT};
    events = pacha_sys_wait_bind(create);
    if (events < 0) {
        return -ENOMEM;
    }
    struct resource root = {.role = BOOT, .cookie = ++sequence, .port = NET_LISTENER, .socket = -1};
    resources = &root;

    unsigned listen = PACHA_READABLE | PACHA_PEER_CLOSED;
    int error = observe(root.port, listen, root.cookie);
    if (!error) {
        error = observe(driver_events, listen, 0);
    }
    if (!error) {
        error = run();
    }
    while (resources != &root) {
        remove_resource(&resources);
    }
    pacha_sys_fd_close(events);
    return error;
}
