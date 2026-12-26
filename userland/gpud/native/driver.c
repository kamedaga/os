/* SPDX-License-Identifier: MIT */
#include "driver.h"
#include "../../kobox2_adapter/gpu_query_message.h"
#include "../../kobox2_adapter/gpu_queue_message.h"
#include <errno.h>
#include <kobox2/gpu_session.h>
#include <kobox2/virtqueue_x86_64.h>
#include <pacha/channel.h>
#include <pachaos/start.h>

static int bind_channel(struct gpu_driver *driver, int fd, uint64_t id)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {
        .address = 0x60000000, .bytes = GPUD_GPU_CHANNEL_SIZE, .source = fd,
        .placement = PACHA_HINT, .protection = rw, .ceiling = rw,
    };
    struct pacha_value address;
    struct pacha_list maps = {(uintptr_t)&map, 1};
    int rc = pacha_sys_memory_map(PACHA_LIBC_SELF, maps, &address, 1);
    if (rc) return rc;
    driver->mapping = (void *)address.value;
    struct ph_ipc *ipc = &driver->session.ipc;
    rc = ph_gpu_channel_bind(&driver->channel, driver->mapping, ipc->generation,
                             id, KB2_VQ_DRIVER, &kb2_vq_x86_64_atomics);
    if (rc) return rc;
    struct ph_ipc_packet bind = {
        .operation = PH_GPU_QUEUE_BIND, .generation = ipc->generation, .value = id,
        .fd_count = 1, .fds = {{fd, PH_GPU_QUERY_RIGHTS}},
    };
    rc = ph_ipc_send(ipc, &bind);
    if (rc) return rc;
    driver->rpc = (struct gpud_gpu_rpc){.ipc = ipc, .channel = &driver->channel,
                                        .mapping = driver->mapping};
    return gpud_gpu_rpc_start_events(&driver->rpc);
}

static int start(struct gpu_driver *driver, struct ph_storage_package *pkg)
{
    struct pacha_resource dma;
    int rc = pacha_sys_device_inspect(PACHA_BOOT_GPU, (struct pacha_value){PACHA_DMA_INFO}, &dma);
    if (rc) return rc;
    if (dma.kind != PACHA_DMA_WINDOW || !dma.bytes) return -ENODEV;
    rc = ph_storage_grant(pkg, 1, PACHA_BOOT_GPU);
    if (rc) return rc;
    /* 全セッションが同じ所有者の一本のチャネルを使う。 */
    struct ph_sandbox_config config = {
        .size = sizeof config, .identity = pkg->identity,
        .artifact_count = pkg->artifact_count, .resource_count = 1,
        .client_id = 1, .gpu_channel_id = 1,
        .device = {.generation = pkg->identity.generation, .object_id = 1,
                   .slot_id = 1, .node_id = 1, .native_device = dma.id},
    };
    rc = ph_driver_start(&driver->session, pkg, &config, "virtio-gpu");
    if (rc) return rc;
    struct pacha_alloc alloc = {
        {PACHA_NO_FD, 0, PH_GPU_QUERY_RIGHTS | PACHA_R_TRANSFER}, GPUD_GPU_CHANNEL_SIZE,
    };
    int fd = pacha_sys_memory_create(alloc);
    if (fd < 0) return fd;
    rc = bind_channel(driver, fd, config.gpu_channel_id);
    int closed = pacha_sys_fd_close(fd);
    return rc ? rc : closed;
}

int gpu_driver_open(struct gpu_driver *driver)
{
    struct ph_bootfs archive = {0};
    int rc = ph_bootfs_open(&archive, PACHA_BOOT_MODULE, 0);
    if (rc) return rc;
    struct ph_storage_package pkg = {0};
    rc = ph_package_open_at(&pkg, &archive, "/srv/kobox2/gpu", 0);
    if (!rc) rc = start(driver, &pkg);
    int released = ph_storage_package_close(&pkg);
    int closed = ph_bootfs_close(&archive);
    if (!rc) rc = released;
    return rc ? rc : closed;
}

int gpu_driver_close(struct gpu_driver *driver)
{
    int rc = ph_storage_stop(&driver->session);
    if (!driver->mapping) return rc;
    struct pacha_range map = {(uintptr_t)driver->mapping, GPUD_GPU_CHANNEL_SIZE};
    int unmapped = pacha_sys_memory_unmap(PACHA_LIBC_SELF, map);
    driver->mapping = NULL;
    return rc ? rc : unmapped;
}

/* OpenとCloseは同一の制御キューで直列化し、対応する応答だけを受理する。 */
int gpu_session(struct gpu_driver *driver, uint32_t node, uint64_t *session)
{
    int close = *session != 0;
    uint32_t op = close ? KB2_GPU_OPCODE_SESSION_CLOSE : KB2_GPU_OPCODE_SESSION_OPEN;
    size_t payload = close ? KB2_GPU_SESSION_CLOSE_REQUEST_SIZE : KB2_GPU_SESSION_OPEN_REQUEST_SIZE;
    size_t header = KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE;
    uint64_t generation = driver->session.ipc.generation;
    kb2_protocol_message_envelope_t msg = {
        .protocol_id = KB2_GPU_PROTOCOL_ID, .opcode = op, .generation = generation,
        .correlation_id = ++driver->sequence, .payload_length = payload,
    };
    unsigned char request[KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE + KB2_GPU_SESSION_OPEN_REQUEST_SIZE];
    unsigned char reply[GPUD_GPU_CONTROL_REPLY_CAPACITY];
    size_t size;
    if (header + payload > sizeof request ||
        kb2_protocol_message_envelope_encode(request, header + payload, &msg)) return -EINVAL;
    kb2_gpu_session_open_t open = {.client_id = 1, .node_type = node};
    int rc = close ? kb2_gpu_session_close_encode(request + header, payload, *session)
                   : kb2_gpu_session_open_encode(request + header, payload, &open);
    if (rc) return -EINVAL;
    rc = gpud_gpu_rpc_call(&driver->rpc, GPUD_GPU_QUEUE_CONTROL, request, header + payload,
                           reply, sizeof reply, &size);
    if (rc) return rc;
    kb2_gpu_session_completion_t result;
    if (kb2_protocol_message_envelope_decode(reply, size, &msg) ||
        msg.protocol_id != KB2_GPU_PROTOCOL_ID || msg.opcode != op || msg.flags ||
        msg.correlation_id != driver->sequence || msg.generation != generation ||
        msg.payload_length != size - header ||
        kb2_gpu_session_completion_decode(reply + header, msg.payload_length, op, &result))
        return -EPROTO;
    if (result.status) return -EIO;
    if (!result.session_id || (close && result.session_id != *session)) return -EPROTO;
    *session = close ? 0 : result.session_id;
    return 0;
}
