/* SPDX-License-Identifier: MIT */
#include "net_socket_service.h"
#include "image_native.h"
#include "runtime_native.h"
#include <errno.h>

static int prepare(void *context, struct ph_ipc_packet *packet)
{
    struct ph_net_socket_service *net = context;
    if (!packet->correlation || packet->generation != net->generation || net->operation)
        return -EPROTO;

    if (packet->operation == PH_NET_ATTACH) {
        if (net->shared || packet->fd_count != 2 || packet->value != PH_NET_BYTES)
            return -EPROTO;

        long address = ph_map_queue(packet->fds[0].fd, PH_NET_BYTES);
        if (address < 0)
            return -ENOMEM;
        net->shared = (void *)address;
        net->notice.fd = packet->fds[1].fd;
        packet->fds[1].fd = PH_IPC_NO_FD;
    } else if (packet->operation != PH_NET_REQUEST || !net->shared || packet->fd_count) {
        return -EPROTO;
    }

    net->operation = packet->operation;
    net->correlation = packet->correlation;
    return 0;
}

static void notify(void *context)
{
    struct ph_net_socket_service *net = context;
    ph_ipc_notify(&net->notice);
}

static int dispatch(void *context, void *port)
{
    struct ph_net_socket_service *net = context;
    /* Linux 実行中に長さや資格情報が書き換わらないよう専用領域に固定する。 */
    memcpy(&net->snapshot, net->shared, sizeof net->snapshot);
    int result = net->request(port, &net->snapshot, notify, net);
    net->snapshot.result = result;
    memcpy(net->shared, &net->snapshot, sizeof net->snapshot);
    return 0;
}

static int complete(void *context, struct ph_ipc *ipc)
{
    struct ph_net_socket_service *net = context;
    struct ph_ipc_packet reply = {
        .operation = net->operation,
        .generation = net->generation,
        .correlation = net->correlation,
        .value = (uint64_t)(int64_t)net->snapshot.result,
    };
    return ph_ipc_send(ipc, &reply);
}

static int release(void *context)
{
    struct ph_net_socket_service *net = context;
    net->operation = 0;
    return 0;
}

static int stop(void *context)
{
    struct ph_net_socket_service *net = context;
    return net->shared ? ph_unmap(net->shared, PH_NET_BYTES) : 0;
}

int ph_net_socket_service_finish(struct ph_net_socket_service *net)
{
    if (net->notice.fd < 0)
        return 0;
    struct ph_ipc_packet owned = {.fd_count = 1, .fds = {{net->notice.fd, 0}}};
    return ph_ipc_packet_release(&owned);
}

int ph_net_socket_service_init(struct ph_net_socket_service *net, void *core,
                               uint64_t generation, struct ph_lifecycle_service *service)
{
    void *request = ph_image_lookup(core, "kobox_linux_net_request");
    if (!request)
        return -ENOENT;

    net->notice.fd = -1;
    net->generation = generation;
    memcpy(&net->request, &request, sizeof request);
    *service = (struct ph_lifecycle_service){
        .context = net,
        .prepare = prepare,
        .dispatch = dispatch,
        .complete = complete,
        .release = release,
        .stop = stop,
    };
    return 0;
}
