/* SPDX-License-Identifier: MIT */
#include "../src/storage_owner.c"
#include <assert.h>

static struct ph_ipc_packet packets[3];
static unsigned packet_count, received, closed;
static long receive_status;
static int close_error;
static struct pacha_fd_info shared_info;

int pacha_fd_get_info(pacha_fd_t fd, struct pacha_fd_info *info)
{
    assert(fd == 70);
    *info = shared_info;
    return 0;
}

int test_exchange(struct ph_ipc_packet *packet, int send, uint64_t deadline)
{
    assert(!send && deadline == UINT64_MAX);
    ++received;
    if (receive_status)
        return receive_status;
    assert(received <= packet_count);
    *packet = packets[received - 1];
    return 0;
}

int test_close(int fd)
{
    assert(fd == 70);
    ++closed;
    return close_error ? PACHA_IO_ERROR : 0;
}

static void reset(struct filed_storage_owner *owner, struct owner_queue *queue)
{
    *owner = (struct filed_storage_owner){.package.identity.generation = 9,
                                          .management.b = -1,
                                          .ipc = {.fd = 60, .generation = 9, .admitted = 1}};
    *queue = (struct owner_queue){.owner = owner, .notify_operation = PH_FS_QUEUE_NOTIFY};
    queue->channel.config.channel_id = 4;
    packets[0] =
        (struct ph_ipc_packet){.operation = PH_FS_QUEUE_NOTIFY, .generation = 9, .value = 2};
    packet_count = 1;
    received = closed = 0;
    receive_status = close_error = 0;
    shared_info = (struct pacha_fd_info){
        .kind = PACHA_FD_KIND_VMO,
        .size = 8192,
        .flags = PACHA_FD_FLAG_CLOEXEC,
        .rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_TRANSFER |
                  PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE};
}

static struct ph_ipc_packet shared_packet(void)
{
    return (struct ph_ipc_packet){.operation = PH_FS_SHARED_ATTACHMENT,
                                  .generation = 9,
                                  .correlation = 41,
                                  .value = 5,
                                  .fd_count = 1,
                                  .fds = {{.fd = 70, .rights = shared_info.rights}}};
}

int main(void)
{
    struct filed_storage_owner owner;
    struct owner_queue queue;
    reset(&owner, &queue);
    assert(!queue_wait(&queue, 2) && received == 1 && !closed);
    reset(&owner, &queue);
    packets[1] = packets[0];
    packets[0].operation = PH_FS_OWNER_NOTIFY;
    packet_count = 2;
    assert(!queue_wait(&queue, 2) && received == 2);
    reset(&owner, &queue);
    queue.notify_operation = PH_FS_EXCHANGE_NOTIFY;
    packets[0].operation = PH_FS_EXCHANGE_NOTIFY;
    packets[0].correlation = 4;
    assert(!queue_wait(&queue, 2));
    reset(&owner, &queue);
    packets[0].operation = PH_FS_EXCHANGE_NOTIFY;
    packets[0].correlation = 5;
    assert(queue_wait(&queue, 2) == -EPROTO);
    reset(&owner, &queue);
    packets[0].value = 3;
    assert(queue_wait(&queue, 2) == -EPROTO);
    reset(&owner, &queue);
    receive_status = PACHA_CLOSED;
    assert(queue_wait(&queue, 2) == -EPIPE && received == 1);
    reset(&owner, &queue);
    receive_status = PACHA_AGAIN;
    assert(queue_wait(&queue, 2) == -EAGAIN);
    reset(&owner, &queue);
    receive_status = PACHA_NO_MEMORY;
    assert(queue_wait(&queue, 2) == -ENOMEM);
    reset(&owner, &queue);
    packets[0].generation = 8;
    assert(queue_wait(&queue, 2) == -ESTALE && !owner.ipc.admitted);
    reset(&owner, &queue);
    packets[0].fd_count = 1;
    packets[0].fds[0].fd = 70;
    assert(queue_wait(&queue, 2) == -EPROTO && closed == 1);
    reset(&owner, &queue);
    packets[0].fd_count = 1;
    packets[0].fds[0].fd = 70;
    close_error = 1;
    assert(queue_wait(&queue, 2) == -EPROTO && !owner.ipc.admitted &&
           owner.ipc.rejected.fd_count == 1 && owner.ipc.rejected.fds[0].fd == 70);
    close_error = 0;
    assert(!ph_ipc_packet_release(&owner.ipc.rejected) && closed == 2);
    reset(&owner, &queue);
    packets[0].generation = 8;
    packets[0].fd_count = 1;
    packets[0].fds[0].fd = 70;
    close_error = 1;
    assert(queue_wait(&queue, 2) == -EIO && owner.ipc.rejected.fds[0].fd == 70);
    close_error = 0;
    assert(!ph_ipc_packet_release(&owner.ipc.rejected) && closed == 2);
    reset(&owner, &queue);
    owner.management.b = 61;
    assert(queue_wait(&queue, 2) == -EPROTO && !received);
    reset(&owner, &queue);
    owner.shared_expected = 41;
    packets[1] = packets[0];
    packets[0] = shared_packet();
    packet_count = 2;
    assert(!queue_wait(&queue, 2) && received == 2 && !closed);
    pacha_fd_t shared_fd = -1;
    assert(!filed_storage_owner_take_shared(&owner, 5, 41, 8192, &shared_fd));
    assert(shared_fd == 70 && !owner.shared_expected && !owner.shared_attachment.fd_count);
    reset(&owner, &queue);
    owner.shared_expected = 41;
    packets[1] = shared_packet();
    packet_count = 2;
    assert(!filed_storage_owner_take_shared(&owner, 5, 41, 8192, &shared_fd));
    assert(shared_fd == 70 && received == 2 && !closed);
    reset(&owner, &queue);
    owner.shared_expected = 41;
    packets[0] = shared_packet();
    assert(filed_storage_owner_take_shared(&owner, 5, 40, 8192, &shared_fd) == -EPROTO &&
           !received);
    packets[0].fds[0].rights |= PACHA_FD_RIGHT_REVOKE;
    assert(filed_storage_owner_take_shared(&owner, 5, 41, 8192, &shared_fd) == -EPROTO);
    assert(owner.failed && owner.shared_attachment.fd_count == 1 && !closed);
    assert(!filed_storage_owner_cancel_shared(&owner) && closed == 1 && !owner.shared_expected);
    reset(&owner, &queue);
    owner.shared_expected = 41;
    packets[0] = shared_packet();
    shared_info.size = 4096;
    assert(filed_storage_owner_take_shared(&owner, 5, 41, 8192, &shared_fd) == -EPROTO);
    assert(!filed_storage_owner_cancel_shared(&owner) && closed == 1);
    reset(&owner, &queue);
    owner.shared_expected = 41;
    packets[0] = shared_packet();
    packets[0].correlation = 42;
    assert(filed_storage_owner_take_shared(&owner, 5, 41, 8192, &shared_fd) == -EPROTO &&
           closed == 1);
    puts("filed shared attachment: early/late ordering, sequence/rights/size checks, retained "
         "failure cleanup PASS");
    puts("filed storage wait: single RECV_WAIT, stale lanes, peer death, generation, ancillary "
         "cleanup PASS");
}
