/* SPDX-License-Identifier: MIT */
#include <filed/storage_owner.h>

#include "../../kobox2_owner/boot.h"
#include "../../kobox2_owner/storage_package.h"
#include "../../kobox2_owner/fs_channel.h"
#include <kobox2/closure.h>
#include <kobox2/pci_function_layout.h>
#include <kobox2/resource_grant.h>
#include <kobox2/sha256.h>
#include <kobox2/virtqueue_x86_64.h>
#include <pacha/capsule.h>
#include <pacha/ipc.h>
#include <pacha/pressure.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef FILED_INTERNAL_RING_ONLY
#include "../tests/internal_microbench_clock.h"
#endif

/* Service admission budgets for queue inventory and its share of sandbox
 * RAM. These do not describe the kernel FD table or Linux RLIMIT_NOFILE. */
enum { owner_client_admission = 1024, owner_queue_admission = 4096 };

static const uint8_t device_schema[32] = KB2_PCI_FUNCTION_SCHEMA_SHA256_BYTES;

struct owner_queue {
    struct filed_storage_owner *owner;
    struct ph_fs_channel channel;
    kb2_vq_chain_t **slots;
    uint16_t *owners;
    pacha_fd_t vmo_fd;
    void *mapping;
    size_t mapping_size;
    uint64_t bind_operation, notify_operation;
    unsigned remote_prepared, remote_bound;
};

struct owner_client_queue {
    struct owner_client_queue *next;
    struct ph_fs_channel_config config;
    uint64_t client, charge;
    int bound, release_sent, released;
};

struct filed_storage_owner {
    storage_filed_bootstrap_t config;
    struct ph_bootfs archive;
    struct ph_storage_package package;
    struct ph_device_authority device;
    kb2_controller_t *controller;
    struct gpud_native_launch launch;
    struct ph_ipc ipc;
    struct pacha_ipc_channel_pair management;
    struct gpud_process_watch watch;
    struct gpud_lifecycle lifecycle;
    struct ph_owner_boot boot;
    struct owner_queue data, credentials;
    struct owner_queue *temporary;
    uint64_t next_exchange;
    struct owner_client_queue *clients;
    uint64_t client_bytes, client_count;
    uint64_t shared_expected;
    struct ph_ipc_packet shared_attachment;
    int started, failed;
    unsigned ram_root;
};

static int receive_shared(struct filed_storage_owner *owner, struct ph_ipc_packet *packet)
{
    if (!owner->shared_expected || owner->shared_attachment.fd_count ||
        packet->correlation != owner->shared_expected || !packet->value || packet->fd_count != 1)
        return -EPROTO;
    owner->shared_attachment = *packet;
    memset(packet, 0, sizeof(*packet));
    return 0;
}

/* RELEASED is deferred by storage until every accepted job of that queue has
 * been collected, so it can arrive while any other management wait owns the
 * receive side: a later data call, a BOUND wait or a shared VMO wait. Record
 * it against the exact queue whose RELEASE was sent. Any other RELEASED is
 * not ours to interpret. */
static int take_release_ack(struct filed_storage_owner *owner, const struct ph_ipc_packet *packet)
{
    if (packet->operation != PH_FS_CLIENT_RELEASED || packet->value || packet->fd_count)
        return 0;
    for (struct owner_client_queue *queue = owner->clients; queue; queue = queue->next)
        if (queue->config.channel_id == packet->correlation) {
            if (!queue->release_sent || queue->released)
                return 0;
            queue->released = 1;
            return 1;
        }
    return 0;
}

static void *allocate(void *context, size_t size)
{
    (void)context;
    return malloc(size);
}

static void deallocate(void *context, void *pointer, size_t size)
{
    (void)context;
    (void)size;
    free(pointer);
}

static int configure_controller(struct filed_storage_owner *owner)
{
    kb2_closure_builder_t *builder = NULL;
    kb2_closure_t *closure = NULL;
    kb2_status_t status = kb2_closure_builder_create(
        allocate, deallocate, NULL, owner->package.identity.manifest_digest, 32, &builder);
    if (status != KB2_STATUS_OK)
        return -ENOMEM;
    for (size_t i = 0; i < owner->package.artifact_count && status == KB2_STATUS_OK; ++i) {
        kb2_closure_manifest_artifact_t artifact;
        if (kb2_closure_manifest_artifact(&owner->package.decoded, i, &artifact)) {
            status = KB2_STATUS_INVALID_ARGUMENT;
            break;
        }
        status = kb2_closure_builder_add_artifact(builder,
                                                  artifact.node_id,
                                                  i ? KB2_ARTIFACT_RELOCATABLE_MODULE
                                                    : KB2_ARTIFACT_SHARED_PROVIDER,
                                                  artifact.content_digest,
                                                  32,
                                                  artifact.namespace_name.data,
                                                  artifact.namespace_name.length);
        if (status == KB2_STATUS_OK)
            status = kb2_closure_builder_set_native_lifecycle(builder, artifact.node_id);
        if (status == KB2_STATUS_OK && (artifact.flags & KB2_CLOSURE_ARTIFACT_FLAG_ROOT))
            status = kb2_closure_builder_mark_root(builder, artifact.node_id);
    }
    for (size_t i = 0; i < kb2_closure_manifest_dependency_count(&owner->package.decoded) &&
                       status == KB2_STATUS_OK;
         ++i) {
        kb2_closure_manifest_dependency_t edge;
        if (kb2_closure_manifest_dependency(&owner->package.decoded, i, &edge)) {
            status = KB2_STATUS_INVALID_ARGUMENT;
            break;
        }
        status = kb2_closure_builder_add_dependency(
            builder, edge.consumer_node_id, edge.provider_node_id);
    }
    if (status == KB2_STATUS_OK && !owner->ram_root)
        status = kb2_closure_builder_add_resource(builder,
                                                  1,
                                                  KB2_RESOURCE_DEVICE,
                                                  device_schema,
                                                  32,
                                                  1,
                                                  1,
                                                  KB2_PCI_FUNCTION_REQUIRED_RIGHTS,
                                                  KB2_PCI_FUNCTION_REQUIRED_RIGHTS,
                                                  KB2_RESOURCE_REQUIRED | KB2_RESOURCE_SHARED);
    for (size_t i = 0;
         i < kb2_closure_manifest_binding_count(&owner->package.decoded) && status == KB2_STATUS_OK;
         ++i) {
        kb2_closure_manifest_binding_t binding;
        if (kb2_closure_manifest_binding(&owner->package.decoded, i, &binding) ||
            binding.slot_id != 1) {
            status = KB2_STATUS_INVALID_ARGUMENT;
            break;
        }
        status = kb2_closure_builder_bind_resource(builder, binding.slot_id, binding.node_id);
    }
    if (status == KB2_STATUS_OK)
        status = kb2_closure_builder_seal(builder, &closure);
    if (status == KB2_STATUS_OK)
        status = kb2_controller_set_closure(owner->controller, closure);
    kb2_closure_destroy(closure);
    kb2_closure_builder_destroy(builder);
    if (status != KB2_STATUS_OK)
        return -EINVAL;
    uint8_t capability_digest[32], channel_digest[32];
    static const char channel_contract[] = PH_OWNER_CHANNEL_CONTRACT;
    kb2_sha256(device_schema, owner->ram_root ? 0 : 32, capability_digest);
    kb2_sha256(channel_contract, sizeof(channel_contract) - 1, channel_digest);
    const uint8_t *const digests[] = {
        owner->package.identity.manifest_digest, capability_digest, channel_digest};
    /* Queue depth bounds outstanding requests; the service RAM budget can
     * reject admission earlier. Kernel capabilities grow independently. */
    if (owner->config.queue_size > UINT64_MAX / owner_queue_admission)
        return -EOVERFLOW;
    uint64_t limits[] = {owner->config.sandbox_ram_bytes,
                         owner_queue_admission,
                         owner_queue_admission,
                         owner_queue_admission * owner->config.queue_size};
    for (unsigned kind = KB2_DIGEST_PROFILE; kind <= KB2_DIGEST_CHANNEL_SET; ++kind)
        if (kb2_controller_set_digest(
                owner->controller, kind, digests[kind - KB2_DIGEST_PROFILE], 32) != KB2_STATUS_OK)
            return -EINVAL;
    for (unsigned kind = 0; kind <= KB2_LIMIT_OUTSTANDING_REQUEST_COUNT; ++kind)
        if (kb2_controller_set_limit(owner->controller, kind, limits[kind]) != KB2_STATUS_OK)
            return -EINVAL;
    return 0;
}

static int bind_resources(struct filed_storage_owner *owner)
{
    uint64_t generation = kb2_controller_generation(owner->controller);
    owner->package.identity.generation = generation;
    if (!owner->ram_root)
        owner->device.generation = generation;
    int error = ph_storage_grant(&owner->package, generation, owner->config.device_fd);
    if (error)
        return error;
    const kb2_action_t *action = kb2_controller_pending_action(owner->controller);
    if (!action || kb2_action_type(action) != KB2_ACTION_ALLOCATE_RESOURCES)
        return -EINVAL;
    return kb2_controller_complete_action(
               owner->controller, generation, kb2_action_token(action), KB2_STATUS_OK, 1, 0) ==
                   KB2_STATUS_OK
               ? 0
               : -EIO;
}

static int wait_packet(struct filed_storage_owner *owner, struct ph_ipc_packet *packet)
{
    for (;;) {
#ifdef FILED_INTERNAL_RING_ONLY
        uint64_t start = filed_bench_collect ? filed_bench_tsc() : 0;
#endif
        int error = ph_ipc_receive(&owner->ipc, owner->package.identity.generation, packet);
#ifdef FILED_INTERNAL_RING_ONLY
        if (filed_bench_collect) {
            filed_bench_wait_cycles[0] += filed_bench_tsc() - start;
            ++filed_bench_wait_counts[0];
            filed_bench_wait_counts[1] += error == -EAGAIN;
        }
#endif
        if (error != -EAGAIN)
            return error;
        struct pacha_pollfd fds[2] = {
            {.fd = owner->ipc.fd, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
            {.fd = owner->launch.process.fd,
             .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP}};
#ifdef FILED_INTERNAL_RING_ONLY
        start = filed_bench_collect ? filed_bench_tsc() : 0;
#endif
        long waited = pacha_fd_wait_many(fds, 2, PACHA_FD_WAIT_FOREVER);
#ifdef FILED_INTERNAL_RING_ONLY
        if (filed_bench_collect) {
            filed_bench_wait_cycles[1] += filed_bench_tsc() - start;
            ++filed_bench_wait_counts[2];
        }
#endif
        /* Drain a final Linux failure report before treating process exit as
         * EOF; a successful send does not prove storage readiness. */
        if (waited > 0 && (fds[0].revents & PACHA_FD_EVENT_READABLE))
            continue;
        return -EPIPE;
    }
}

static int send_packet(struct filed_storage_owner *owner, struct ph_ipc_packet *packet)
{
    for (;;) {
        int error = ph_ipc_send(&owner->ipc, packet);
        if (error != -EAGAIN)
            return error;
        struct pacha_pollfd fds[2] = {
            {.fd = owner->ipc.fd, .events = PACHA_FD_EVENT_WRITABLE | PACHA_FD_EVENT_HANGUP},
            {.fd = owner->launch.process.fd,
             .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP}};
        long waited = pacha_fd_wait_many(fds, 2, PACHA_FD_WAIT_FOREVER);
        if (waited <= 0 || fds[1].revents || (fds[0].revents & PACHA_FD_EVENT_HANGUP))
            return -EPIPE;
    }
}

int filed_storage_owner_bind_backlight(struct filed_storage_owner *owner, pacha_fd_t fd)
{
    if (!owner || !owner->started || owner->failed || fd < 16)
        return -ENODEV;
    struct ph_ipc_packet packet = {.operation = PH_FS_BACKLIGHT_BIND,
                                   .generation = owner->package.identity.generation,
                                   .fd_count = 1,
                                   .fds = {{.fd = fd, .rights = PH_FS_BACKLIGHT_RIGHTS}}};
    return send_packet(owner, &packet);
}

int filed_storage_owner_client_config(struct filed_storage_owner *owner,
                                      uint64_t client,
                                      uint64_t minimum,
                                      struct ph_fs_channel_config *config)
{
    if (!owner || !config || !owner->started || owner->failed)
        return -EPIPE;
    if (!client)
        return -EINVAL;
    if (owner->next_exchange == UINT64_MAX)
        return -EOVERFLOW;
    uint64_t budget = owner->config.sandbox_ram_bytes / 4;
    /* The owner's large control arena is not a per-process reservation.
     * Derive idle client capacity from RAM and the service client admission budget;
     * larger operations request their own exact authenticated lease below. */
    uint64_t base_arena = (budget / (2 * owner_client_admission)) & ~4095ull;
    if (base_arena < 4096)
        base_arena = 4096;
    if (base_arena > owner->config.queue_arena_bytes)
        base_arena = owner->config.queue_arena_bytes;
    *config =
        (struct ph_fs_channel_config){.generation = owner->package.identity.generation,
                                      .channel_id = owner->next_exchange + 1,
                                      .arena_bytes = minimum > base_arena ? minimum : base_arena,
                                      .queue_size = (uint32_t)owner->config.queue_size};
    size_t bytes, offset;
    if (ph_fs_channel_layout(config, &bytes, &offset))
        return -EOVERFLOW;
    /* Transport gets one quarter of configured sandbox RAM. Charge shared
     * backing, a worst-case immutable Linux input snapshot, and private ring
     * inventory together; keep the rest for VFS/cache/runtime. This is an
     * aggregate admission budget, never a pathname or file-size restriction.
     * Two retained filed capabilities per lease get half the real FD table;
     * the other half remains available to control/exec/device operations. */
    uint64_t inventory = 4096 + config->queue_size * (sizeof(kb2_vq_chain_t *) + sizeof(uint16_t) +
                                                      sizeof(kb2_vq_segment_t) +
                                                      (sizeof(struct ph_fs_pending) + 8) / 2);
    if (config->arena_bytes > UINT64_MAX - bytes ||
        inventory > UINT64_MAX - bytes - config->arena_bytes)
        return -EOVERFLOW;
    uint64_t charge = bytes + config->arena_bytes + inventory;
    if (charge > budget)
        return -ENOMEM;
    if (owner->client_bytes > budget - charge || owner->client_count >= owner_client_admission)
        return -EAGAIN;
    struct owner_client_queue *reserved = calloc(1, sizeof(*reserved));
    if (!reserved)
        return -ENOMEM;
    *reserved = (struct owner_client_queue){
        .config = *config, .client = client, .charge = charge, .next = owner->clients};
    /* PREPARE may have been observed even when its send fails. Keep this
     * reservation and its charge until ACK or terminal sandbox teardown. */
    owner->clients = reserved;
    owner->client_bytes += charge;
    ++owner->client_count;
    ++owner->next_exchange;
    /* Reserve authority in ID order, before handing config to a client.
     * Different clients can subsequently attach in any order without reviving
     * a retired ID or making their scheduling part of authentication. */
    struct ph_ipc_packet packet = {.operation = PH_FS_CLIENT_PREPARE,
                                   .generation = config->generation,
                                   .correlation = config->channel_id,
                                   .value = client};
    int error = send_packet(owner, &packet);
    if (error)
        owner->failed = 1;
    return error;
}

static int client_ack(struct filed_storage_owner *owner, uint64_t id, uint64_t operation)
{
    for (;;) {
        struct ph_ipc_packet packet = {0};
        int error = wait_packet(owner, &packet);
        int acknowledged = packet.operation == operation && packet.correlation == id &&
                           !packet.value && !packet.fd_count;
        /* Used doorbells can outlive a synchronously collected owner call.
         * Drain only known base-lane hints, never swallow a different ACK. */
        int stale =
            (packet.operation == PH_FS_QUEUE_NOTIFY || packet.operation == PH_FS_OWNER_NOTIFY) &&
            !packet.correlation && packet.value == 2 && !packet.fd_count;
        int released = !error && !acknowledged && take_release_ack(owner, &packet);
        if (!error && !acknowledged && !stale && !released)
            error = -EPROTO;
        int closed = ph_ipc_packet_release(&packet);
        if (closed) {
            owner->ipc.rejected = packet;
            owner->ipc.admitted = 0;
        }
        if (error || closed)
            return error ? error : closed;
        if (acknowledged)
            return 0;
    }
}

/* Consumes one queued management packet that no call is waiting for.
 * 1: consumed, 0: none queued. */
static int receive_idle(struct filed_storage_owner *owner)
{
    struct ph_ipc_packet packet = {0};
    int error = ph_ipc_receive(&owner->ipc, owner->package.identity.generation, &packet);
    if (error == -EAGAIN)
        return 0;
    int stale =
        (packet.operation == PH_FS_QUEUE_NOTIFY || packet.operation == PH_FS_OWNER_NOTIFY) &&
        !packet.correlation && packet.value == 2 && !packet.fd_count;
    if (!error && packet.operation == PH_FS_SHARED_ATTACHMENT)
        error = receive_shared(owner, &packet);
    else if (!error && !stale && !take_release_ack(owner, &packet))
        error = -EPROTO;
    int closed = ph_ipc_packet_release(&packet);
    if (closed) {
        owner->ipc.rejected = packet;
        owner->ipc.admitted = 0;
    }
    if (error || closed) {
        owner->failed = 1;
        return error ? error : closed;
    }
    return 1;
}

int filed_storage_owner_client_bind(struct filed_storage_owner *owner,
                                    const struct ph_fs_channel_config *config,
                                    pacha_fd_t vmo_fd,
                                    pacha_fd_t doorbell_fd)
{
    if (!owner || !owner->started || owner->failed)
        return -EPIPE;
    if (!config || config->generation != owner->package.identity.generation ||
        config->channel_id <= 2 || config->channel_id > owner->next_exchange ||
        config->queue_size != owner->config.queue_size || !config->arena_bytes || vmo_fd < 16 ||
        doorbell_fd < 16 || vmo_fd == doorbell_fd)
        return -EINVAL;
    struct owner_client_queue *reserved = owner->clients;
    while (reserved && reserved->config.channel_id != config->channel_id)
        reserved = reserved->next;
    if (!reserved || reserved->config.generation != config->generation ||
        reserved->config.arena_bytes != config->arena_bytes ||
        reserved->config.queue_size != config->queue_size)
        return -EINVAL;
    if (reserved->bound)
        return -EEXIST;
    reserved->bound = 1;
    struct ph_ipc_packet packet = {
        .operation = PH_FS_CLIENT_BIND,
        .generation = config->generation,
        .correlation = config->channel_id,
        .value = config->arena_bytes,
        .fd_count = 2,
        .fds = {
            {.fd = (uint64_t)vmo_fd,
             .rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE},
            {.fd = (uint64_t)doorbell_fd, .rights = PH_FS_CLIENT_DOORBELL_RIGHTS}}};
    int error = send_packet(owner, &packet);
    if (!error)
        error = client_ack(owner, config->channel_id, PH_FS_CLIENT_BOUND);
    /* A failed publication/ACK is ambiguous. Stop new owner work; only
     * terminal sandbox teardown can release the caller's uncertain lease. */
    if (error)
        owner->failed = 1;
    return error;
}

static struct owner_client_queue **client_queue(struct filed_storage_owner *owner, uint64_t id)
{
    struct owner_client_queue **cursor = &owner->clients;
    while (*cursor && (*cursor)->config.channel_id != id)
        cursor = &(*cursor)->next;
    return cursor;
}

int filed_storage_owner_client_release_begin(struct filed_storage_owner *owner, uint64_t id)
{
    if (!owner || !owner->started || owner->failed)
        return -EPIPE;
    if (id <= 2 || id > owner->next_exchange)
        return -EINVAL;
    struct owner_client_queue *queue = *client_queue(owner, id);
    if (!queue)
        return -ENOENT;
    if (queue->release_sent)
        return 0;
    struct ph_ipc_packet packet = {.operation = PH_FS_CLIENT_RELEASE,
                                   .generation = owner->package.identity.generation,
                                   .correlation = id};
    /* A failed send may still have been observed; never resend it. */
    queue->release_sent = 1;
    int error = send_packet(owner, &packet);
    if (error)
        owner->failed = 1;
    return error;
}

int filed_storage_owner_client_release_poll(struct filed_storage_owner *owner, uint64_t id)
{
    if (!owner || !owner->started || owner->failed)
        return -EPIPE;
    if (id <= 2 || id > owner->next_exchange)
        return -EINVAL;
    struct owner_client_queue **cursor = client_queue(owner, id);
    if (!*cursor || !(*cursor)->release_sent)
        return -ENOENT;
    if (!(*cursor)->released)
        return 0;
    struct owner_client_queue *released = *cursor;
    *cursor = released->next;
    owner->client_bytes -= released->charge;
    --owner->client_count;
    free(released);
    return 1;
}

int filed_storage_owner_receive_pending(struct filed_storage_owner *owner)
{
    if (!owner || !owner->started || owner->failed)
        return -EPIPE;
    for (;;) {
        int received = receive_idle(owner);
        if (received <= 0)
            return received;
    }
}

pacha_fd_t filed_storage_owner_event_fd(const struct filed_storage_owner *owner)
{
    return owner && owner->started && !owner->failed ? owner->ipc.fd : -1;
}

static int open_queue(struct filed_storage_owner *owner,
                      struct owner_queue *queue,
                      uint64_t id,
                      uint64_t bind_operation,
                      uint64_t notify_operation,
                      uint64_t arena_bytes,
                      uint64_t prepare_operation,
                      uint64_t client)
{
    queue->owner = owner;
    queue->bind_operation = bind_operation;
    queue->notify_operation = notify_operation;
    struct ph_fs_channel_config config = {.generation = owner->package.identity.generation,
                                          .channel_id = id,
                                          .arena_bytes = arena_bytes,
                                          .queue_size = (uint32_t)owner->config.queue_size};
    size_t arena_offset;
    int error = ph_fs_channel_layout(&config, &queue->mapping_size, &arena_offset);
    if (error)
        return error;
    queue->slots = calloc(config.queue_size, sizeof(*queue->slots));
    queue->owners = calloc(config.queue_size, sizeof(*queue->owners));
    if (!queue->slots || !queue->owners)
        return -ENOMEM;
    const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
                            PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_MAP_READ |
                            PACHA_FD_RIGHT_MAP_WRITE;
    /* Both endpoints use CPU mappings. Ring headers fault in during bind;
     * request and reply payloads need backing only as slots are used. */
    queue->vmo_fd = pacha_vmo_create(queue->mapping_size, rights, PACHA_VMO_CREATE_ZERO_ON_DEMAND);
    if (queue->vmo_fd < 16)
        return queue->vmo_fd < 0 ? queue->vmo_fd : -ENOMEM;
    queue->mapping = pacha_mmap(queue->vmo_fd,
                                queue->mapping_size,
                                PACHA_PROT_READ | PACHA_PROT_WRITE,
                                PACHA_MMAP_SHARED,
                                0);
    if (!queue->mapping)
        return -ENOMEM;
    error = ph_fs_channel_bind(&queue->channel,
                               queue->mapping,
                               queue->mapping_size,
                               &config,
                               KB2_VQ_DRIVER,
                               &kb2_vq_x86_64_atomics,
                               queue->slots,
                               queue->owners);
    if (error)
        return error;
    if (prepare_operation) {
        struct ph_ipc_packet prepare = {.operation = prepare_operation,
                                        .generation = owner->package.identity.generation,
                                        .correlation = id,
                                        .value = client};
        error = send_packet(owner, &prepare);
        if (error)
            return error;
        queue->remote_prepared = 1;
    }
    struct ph_ipc_packet packet = {
        .operation = bind_operation,
        .generation = owner->package.identity.generation,
        .correlation = bind_operation == PH_FS_EXCHANGE_BIND ? id : 0,
        .value = bind_operation == PH_FS_EXCHANGE_BIND ? arena_bytes : id,
        .fd_count = 1,
        .fds = {{.fd = (uint64_t)queue->vmo_fd,
                 .rights =
                     PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE}}};
    error = send_packet(owner, &packet);
    if (!error)
        queue->remote_bound = 1;
    /* Binding is ordered on the management channel. The caller's subsequent
     * owner HELLO, not enqueue success, proves the queue has been accepted. */
    return error;
}

static int queue_notify(void *context, uint32_t notification)
{
    struct owner_queue *queue = context;
    struct ph_ipc_packet packet = {.operation = queue->notify_operation,
                                   .generation = queue->owner->package.identity.generation,
                                   .correlation = queue->notify_operation == PH_FS_EXCHANGE_NOTIFY
                                                      ? queue->channel.config.channel_id
                                                      : 0,
                                   .value = notification};
    return send_packet(queue->owner, &packet);
}

static int queue_wait(void *context, uint32_t notification)
{
    struct owner_queue *queue = context;
    /* The boot transaction closes our copy of the sandbox endpoint before
     * admitting data calls. RECV_WAIT then reports peer death directly; an
     * extra process poll would only add a readiness wake and another RECV.
     * Startup/teardown retain wait_packet's process-watch multiplexing. */
    if (queue->owner->management.b >= 16)
        return -EPROTO;
    for (;;) {
        struct ph_ipc_packet packet = {0};
#ifdef FILED_INTERNAL_RING_ONLY
        uint64_t start = filed_bench_collect ? filed_bench_tsc() : 0;
#endif
        int error = ph_ipc_receive_wait(&queue->owner->ipc,
                                        queue->owner->package.identity.generation,
                                        &packet,
                                        PACHA_FD_WAIT_FOREVER);
#ifdef FILED_INTERNAL_RING_ONLY
        if (filed_bench_collect) {
            filed_bench_wait_cycles[0] += filed_bench_tsc() - start;
            ++filed_bench_wait_counts[0];
            filed_bench_wait_counts[1] += error == -EAGAIN;
        }
#endif
        int known_lane =
            (packet.operation == PH_FS_QUEUE_NOTIFY || packet.operation == PH_FS_OWNER_NOTIFY) &&
            !packet.correlation;
        if (!error && packet.operation == PH_FS_SHARED_ATTACHMENT) {
            error = receive_shared(queue->owner, &packet);
            if (!error)
                continue;
        }
        if (!error && take_release_ack(queue->owner, &packet))
            continue;
        int temporary_lane = packet.operation == PH_FS_EXCHANGE_NOTIFY &&
                             packet.correlation == queue->channel.config.channel_id &&
                             queue->notify_operation == PH_FS_EXCHANGE_NOTIFY;
        if (!error &&
            ((!known_lane && !temporary_lane) || packet.value != notification || packet.fd_count))
            error = -EPROTO;
        int own_lane = packet.operation == queue->notify_operation &&
                       (queue->notify_operation != PH_FS_EXCHANGE_NOTIFY || temporary_lane);
        int closed = ph_ipc_packet_release(&packet);
        if (closed) {
            /* Unexpected ancillary capabilities still belong to us after a
             * failed close. Keep them in endpoint cleanup inventory instead
             * of dropping the only record when this stack packet expires. */
            queue->owner->ipc.rejected = packet;
            queue->owner->ipc.admitted = 0;
        }
        if (error || closed)
            return error ? error : closed;
        /* The ring can complete before its advisory doorbell is consumed.
         * Drain a stale other-lane wake; only the ring proves completion. */
        if (own_lane)
            return 0;
    }
}

static int create_owner(pacha_fd_t bootfs_fd,
                        uint64_t bootfs_size,
                        const storage_filed_bootstrap_t *bootstrap,
                        unsigned ram_root,
                        struct filed_storage_owner **out)
{
    if (!out || !bootstrap || bootfs_fd < 0 ||
        (ram_root
             ? (bootstrap->device_fd || storage_root_uuid_valid(bootstrap->root_partuuid) ||
                storage_root_uuid_valid(bootstrap->root_uuid) || bootstrap->root_fstype[0])
             : (bootstrap->device_fd < 16 || !storage_root_uuid_valid(bootstrap->root_partuuid) ||
                !storage_root_uuid_valid(bootstrap->root_uuid) ||
                !storage_root_fstype_valid(bootstrap->root_fstype))) ||
        !bootstrap->sandbox_ram_bytes || bootstrap->queue_size > UINT32_MAX ||
        !bootstrap->queue_arena_bytes)
        return -EINVAL;
    *out = NULL;
    struct filed_storage_owner *owner = calloc(1, sizeof(*owner));
    if (!owner)
        return -ENOMEM;
    owner->config = *bootstrap;
    owner->ram_root = ram_root;
    owner->next_exchange = 2;
    owner->management = (struct pacha_ipc_channel_pair){.a = -1, .b = -1};
    struct pacha_capsule_info info = {0};
    int error = ram_root ? 0 : pacha_capsule_query((pacha_fd_t)bootstrap->device_fd, &info);
    uint64_t required = PH_DEVICE_FUNCTION_RIGHTS | PACHA_FD_RIGHT_TRANSFER;
    if (!ram_root && !error &&
        (info.kind != PACHA_CAPSULE_KIND_DEVICE || !info.device ||
         (info.rights & required) != required || !(info.flags & PACHA_CAPSULE_DMA_TRANSLATED) ||
         (info.flags & PACHA_CAPSULE_DMA_QUARANTINED)))
        error = -EACCES;
    if (!ram_root)
        owner->device = (struct ph_device_authority){
            .object_id = 1, .native_device = info.device, .slot_id = 1, .node_id = 1};
    if (!error)
        error = ph_bootfs_open(&owner->archive, bootfs_fd, bootfs_size);
    if (!error)
        error = ph_storage_package_open(&owner->package, &owner->archive, ram_root);
    if (!error &&
        kb2_controller_create(allocate, deallocate, NULL, &owner->controller) != KB2_STATUS_OK)
        error = -ENOMEM;
    if (!error)
        error = configure_controller(owner);
    if (error) {
        (void)filed_storage_owner_destroy(owner);
        return error;
    }
    *out = owner;
    return 0;
}

int filed_storage_owner_create(pacha_fd_t fd,
                               uint64_t size,
                               const storage_filed_bootstrap_t *bootstrap,
                               struct filed_storage_owner **out)
{
    return create_owner(fd, size, bootstrap, 0, out);
}

int filed_storage_owner_create_ram(pacha_fd_t fd,
                                   uint64_t size,
                                   uint64_t ram_bytes,
                                   struct filed_storage_owner **out)
{
    const storage_filed_bootstrap_t policy = {
        .sandbox_ram_bytes = ram_bytes, .queue_size = 64, .queue_arena_bytes = 16u << 20};
    return create_owner(fd, size, &policy, 1, out);
}

const struct ph_bootfs *filed_storage_owner_archive(const struct filed_storage_owner *owner)
{
    return owner ? &owner->archive : NULL;
}

/* The boot parent grants this private export channel only to FileD. Its
 * peer is held by seed0root, never published as an ordinary FS endpoint.
 * Retain EXPORT_FD until owner exit, so its peer is a FileD death witness. */
static int export_pressure(struct filed_storage_owner *owner)
{
    struct pacha_fd_info info = {0};
    if (pacha_fd_get_info(PACHA_PRESSURE_EXPORT_FD, &info))
        return 0;
    if (info.kind != PACHA_FD_KIND_CHANNEL)
        return -EINVAL;
    struct pacha_ipc_channel_pair pair = {.a = -1, .b = -1};
    int error = pacha_ipc_channel_create(&pair, PACHA_PRESSURE_RIGHTS | PACHA_FD_RIGHT_TRANSFER, 0);
    if (error)
        return error;
    struct ph_ipc_packet bind = {.operation = PACHA_PRESSURE_BIND,
                                 .generation = owner->package.identity.generation,
                                 .fd_count = 1,
                                 .fds = {{.fd = pair.b, .rights = PACHA_PRESSURE_RIGHTS}}};
    error = send_packet(owner, &bind);
    if (!error) {
        uint64_t watch = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL |
                         PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER;
        struct pacha_ipc_fd fds[2] = {
            {.fd = pair.a,
             .rights = PACHA_PRESSURE_RIGHTS | PACHA_FD_RIGHT_TRANSFER,
             .flags = PACHA_FD_FLAG_CLOEXEC},
            {.fd = owner->launch.process.fd, .rights = watch, .flags = PACHA_FD_FLAG_CLOEXEC}};
        struct pacha_ipc_msg message = {.word0 = PACHA_PRESSURE_REGISTER,
                                        .word1 = owner->package.identity.generation,
                                        .fds = fds,
                                        .fd_count = 2};
        error = pacha_ipc_send(PACHA_PRESSURE_EXPORT_FD, &message);
    }
    (void)pacha_fd_close(pair.a);
    (void)pacha_fd_close(pair.b);
    return error;
}

int filed_storage_owner_start(struct filed_storage_owner *owner)
{
    if (!owner || owner->started || owner->failed || owner->boot.phase)
        return -EINVAL;
    kb2_status_t controller_status = kb2_controller_start(owner->controller);
    int error = controller_status == KB2_STATUS_OK ? 0 : -EIO;
    if (error)
        fprintf(stderr,
                "[filed-storage] controller start status=%u state=%u\n",
                (unsigned)controller_status,
                (unsigned)kb2_controller_state(owner->controller));
    if (!error) {
        error = bind_resources(owner);
        if (error)
            fprintf(stderr,
                    "[filed-storage] resource bind status=%d state=%u\n",
                    error,
                    (unsigned)kb2_controller_state(owner->controller));
    }
    struct ph_sandbox_config sandbox = {
        .size = sizeof(struct ph_sandbox_config),
        .identity = owner->package.identity,
        .artifact_count = owner->package.artifact_count,
        .resource_count = owner->ram_root ? 0 : 1,
        .device = owner->device,
        .storage_devices_address = owner->ram_root ? 0 : PH_SANDBOX_STORAGE_DEVICES_ADDRESS,
        .storage_device_count = owner->ram_root ? 0 : 1,
        .fs_root_kind = owner->ram_root ? PH_FS_ROOT_TMPFS : PH_FS_ROOT_DISK,
        .fs_channel_id = 1,
        .fs_owner_channel_id = 2,
        .fs_arena_bytes = owner->config.queue_arena_bytes,
        .ram_bytes = owner->config.sandbox_ram_bytes,
        .fs_queue_size = (uint32_t)owner->config.queue_size};
    memcpy(sandbox.root_partuuid, owner->config.root_partuuid, 16);
    memcpy(sandbox.root_uuid, owner->config.root_uuid, 16);
    memcpy(sandbox.root_fstype, owner->config.root_fstype, sizeof(sandbox.root_fstype));
    const struct gpud_launch_blob storage_devices = {.bytes = &owner->device,
                                                     .size = sizeof(owner->device),
                                                     .address = PH_SANDBOX_STORAGE_DEVICES_ADDRESS};
    struct ph_owner_boot_config start = {.controller = owner->controller,
                                         .launch = &owner->launch,
                                         .ipc = &owner->ipc,
                                         .management = &owner->management,
                                         .watch = &owner->watch,
                                         .lifecycle = &owner->lifecycle,
                                         .resource_set_id = 1,
                                         .sandbox_id = 1,
                                         .sandbox_config = &sandbox,
                                         .image = owner->package.sandbox,
                                         .image_size = owner->package.sandbox_size,
                                         .items = owner->package.items,
                                         .artifact_count = owner->package.artifact_count,
                                         .resource_count = owner->ram_root ? 0 : 1,
                                         .log_endpoint_fd = -1};
    start.extra_blobs = owner->ram_root ? NULL : &storage_devices;
    start.extra_blob_count = owner->ram_root ? 0 : 1;
    if (!error) {
        kb2_status_t status = ph_owner_boot_begin(&owner->boot, &start);
        if (status != KB2_STATUS_OK) {
            fprintf(stderr,
                    "[filed-storage] start begin status=%u phase=%u native=%d\n",
                    (unsigned)status,
                    (unsigned)owner->boot.phase,
                    owner->boot.native_error);
            error = -EIO;
        }
    }
    while (!error && owner->boot.phase != PH_OWNER_BOOT_COMPLETE) {
        kb2_status_t status = ph_owner_boot_step(&owner->boot);
        if (status != KB2_STATUS_OK && status != KB2_STATUS_ACTION_PENDING) {
            fprintf(stderr,
                    "[filed-storage] start step status=%u phase=%u native=%d\n",
                    (unsigned)status,
                    (unsigned)owner->boot.phase,
                    owner->boot.native_error);
            error = -EIO;
        }
    }
    while (!error) {
        kb2_status_t status = gpud_lifecycle_ready(&owner->lifecycle);
        if (status == KB2_STATUS_OK)
            break;
        if (status != KB2_STATUS_ACTION_PENDING) {
            fprintf(stderr,
                    "[filed-storage] Linux ready status=%u phase=%u native=%d\n",
                    (unsigned)status,
                    (unsigned)owner->boot.phase,
                    owner->boot.native_error);
            error = -EIO;
            break;
        }
        struct pacha_pollfd fds[2] = {
            {.fd = owner->ipc.fd, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
            {.fd = owner->launch.process.fd,
             .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP}};
        long waited = pacha_fd_wait_many(fds, 2, PACHA_FD_WAIT_FOREVER);
        if (waited <= 0 || (!(fds[0].revents & PACHA_FD_EVENT_READABLE) && fds[1].revents))
            error = -EPIPE;
    }
    if (!error)
        error = open_queue(owner,
                           &owner->data,
                           1,
                           PH_FS_QUEUE_BIND,
                           PH_FS_QUEUE_NOTIFY,
                           owner->config.queue_arena_bytes,
                           0,
                           0);
    if (!error)
        error = open_queue(owner,
                           &owner->credentials,
                           2,
                           PH_FS_OWNER_BIND,
                           PH_FS_OWNER_NOTIFY,
                           owner->config.queue_arena_bytes,
                           0,
                           0);
    if (!error)
        error = export_pressure(owner);
    if (error)
        owner->failed = 1;
    else
        owner->started = 1;
    return error;
}

static int close_queue(struct owner_queue *queue);

static int release_exchange(struct owner_queue *queue)
{
    struct filed_storage_owner *owner = queue->owner;
    uint64_t id = queue->channel.config.channel_id;
    struct ph_ipc_packet release = {.operation = PH_FS_EXCHANGE_RELEASE,
                                    .generation = owner->package.identity.generation,
                                    .correlation = id};
    int error = send_packet(owner, &release);
    while (!error) {
        struct ph_ipc_packet packet = {0};
        error = wait_packet(owner, &packet);
        int acknowledgement = packet.operation == PH_FS_EXCHANGE_RELEASED &&
                              packet.correlation == id && !packet.value && !packet.fd_count;
        int stale_wake =
            packet.value == 2 && !packet.fd_count &&
            (((packet.operation == PH_FS_QUEUE_NOTIFY || packet.operation == PH_FS_OWNER_NOTIFY) &&
              !packet.correlation) ||
             (packet.operation == PH_FS_EXCHANGE_NOTIFY && packet.correlation == id));
        int released = !error && !acknowledgement && take_release_ack(owner, &packet);
        if (!error && !acknowledgement && !stale_wake && !released)
            error = -EPROTO;
        int closed = ph_ipc_packet_release(&packet);
        if (!error)
            error = closed;
        if (!error && acknowledgement) {
            queue->remote_prepared = queue->remote_bound = 0;
            return 0;
        }
    }
    return error;
}

static int storage_call(struct filed_storage_owner *owner,
                        const uint8_t *request,
                        size_t size,
                        uint8_t *response,
                        size_t capacity,
                        size_t *used,
                        int control,
                        void *data,
                        kb2_fs_response_t *decoded_response)
{
    if (!owner || !owner->started || owner->failed)
        return -EPIPE;
    kb2_fs_request_t decoded;
    if (kb2_fs_request_decode(request, size, size, &decoded))
        return -EPROTO;
    struct owner_queue *queue = control ? &owner->credentials : &owner->data;
    if (size > SIZE_MAX - capacity)
        return -EOVERFLOW;
    int exchange = size + capacity > owner->config.queue_arena_bytes;
    if (exchange) {
        if (owner->temporary || owner->next_exchange == UINT64_MAX)
            return -EOVERFLOW;
        owner->temporary = calloc(1, sizeof(*owner->temporary));
        if (!owner->temporary)
            return -ENOMEM;
        uint64_t prepare =
            queue == &owner->credentials ? PH_FS_EXCHANGE_OWNER_PREPARE : PH_FS_EXCHANGE_PREPARE;
        queue = owner->temporary;
        int error = open_queue(owner,
                               queue,
                               ++owner->next_exchange,
                               PH_FS_EXCHANGE_BIND,
                               PH_FS_EXCHANGE_NOTIFY,
                               size + capacity,
                               prepare,
                               decoded.client);
        if (error) {
            /* Published backing objects remain pinned until retirement, even
             * when a later management send fails before the first request. */
            if (queue->remote_prepared || queue->remote_bound)
                owner->failed = 1;
            else if (!close_queue(queue)) {
                free(queue);
                owner->temporary = NULL;
            } else
                owner->failed = 1;
            return error;
        }
    }
    struct ph_fs_channel_wait wait = {.context = queue, .notify = queue_notify, .wait = queue_wait};
    if (decoded.opcode == KB2_FILESYSTEM_OP_SHARED_FILE_VMO) {
        if (!control || owner->shared_expected || owner->shared_attachment.fd_count)
            return -EPROTO;
        owner->shared_expected = decoded.sequence;
    }
    int error =
        decoded_response
            ? ph_fs_channel_call_split(&queue->channel,
                                       request,
                                       size,
                                       decoded_response,
                                       data,
                                       capacity - KB2_FILESYSTEM_RESPONSE_SIZE,
                                       used,
                                       &wait)
            : ph_fs_channel_call(&queue->channel, request, size, response, capacity, used, &wait);
    if (!error && exchange)
        error = release_exchange(queue);
    if (!error && exchange)
        error = close_queue(queue);
    if (!error && exchange) {
        free(queue);
        owner->temporary = NULL;
    }
    if (error)
        owner->failed = 1;
    return error;
}

int filed_storage_owner_take_shared(struct filed_storage_owner *owner,
                                    uint64_t id,
                                    uint64_t sequence,
                                    uint64_t length,
                                    pacha_fd_t *fd)
{
    if (!owner || !fd || !id || owner->shared_expected != sequence || owner->management.b >= 16)
        return -EPROTO;
    while (!owner->shared_attachment.fd_count) {
        struct ph_ipc_packet packet = {0};
        // Data admission has closed our copy of the sandbox endpoint. Use
        // the same peer-death-aware blocking receive as queue_wait, including
        // when the ring reply raced ahead of the ancillary capability.
        int error = ph_ipc_receive_wait(
            &owner->ipc, owner->package.identity.generation, &packet, PACHA_FD_WAIT_FOREVER);
        if (!error && packet.operation == PH_FS_SHARED_ATTACHMENT)
            error = receive_shared(owner, &packet);
        else if (!error && take_release_ack(owner, &packet)) {
        } else if (!error && (packet.fd_count || packet.correlation ||
                              (packet.operation != PH_FS_OWNER_NOTIFY &&
                               packet.operation != PH_FS_QUEUE_NOTIFY)))
            error = -EPROTO;
        int closed = ph_ipc_packet_release(&packet);
        if (closed) {
            owner->ipc.rejected = packet;
            owner->ipc.admitted = 0;
        }
        if (error || closed) {
            owner->failed = 1;
            return error ? error : closed;
        }
    }
    struct ph_ipc_packet *packet = &owner->shared_attachment;
    const uint64_t base = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_TRANSFER |
                          PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_MAP_READ;
    const uint64_t allowed = base | PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_MAP_EXEC;
    struct pacha_fd_info info;
    if (packet->value != id || packet->correlation != sequence ||
        packet->fds[0].rights & ~allowed || (packet->fds[0].rights & base) != base ||
        pacha_fd_get_info(packet->fds[0].fd, &info) || info.kind != PACHA_FD_KIND_VMO ||
        info.size != length || info.rights != packet->fds[0].rights ||
        info.flags != PACHA_FD_FLAG_CLOEXEC) {
        owner->failed = 1;
        return -EPROTO;
    }
    *fd = packet->fds[0].fd;
    memset(packet, 0, sizeof(*packet));
    owner->shared_expected = 0;
    return 0;
}

int filed_storage_owner_cancel_shared(struct filed_storage_owner *owner)
{
    if (!owner)
        return -EINVAL;
    int error = ph_ipc_packet_release(&owner->shared_attachment);
    if (!error)
        owner->shared_expected = 0;
    return error;
}

int filed_storage_owner_call(struct filed_storage_owner *owner,
                             const uint8_t *request,
                             size_t size,
                             uint8_t *response,
                             size_t capacity,
                             size_t *used)
{
    return storage_call(owner, request, size, response, capacity, used, 0, NULL, NULL);
}

int filed_storage_owner_control_call(struct filed_storage_owner *owner,
                                     const uint8_t *request,
                                     size_t size,
                                     uint8_t *response,
                                     size_t capacity,
                                     size_t *used)
{
    return storage_call(owner, request, size, response, capacity, used, 1, NULL, NULL);
}

int filed_storage_owner_call_split(struct filed_storage_owner *owner,
                                   const uint8_t *request,
                                   size_t size,
                                   kb2_fs_response_t *response,
                                   void *data,
                                   size_t capacity,
                                   size_t *used)
{
    if (!response || (capacity && !data) || capacity > SIZE_MAX - KB2_FILESYSTEM_RESPONSE_SIZE)
        return -EINVAL;
    return storage_call(owner,
                        request,
                        size,
                        NULL,
                        KB2_FILESYSTEM_RESPONSE_SIZE + capacity,
                        used,
                        0,
                        data,
                        response);
}

int filed_storage_owner_control_call_split(struct filed_storage_owner *owner,
                                           const uint8_t *request,
                                           size_t size,
                                           kb2_fs_response_t *response,
                                           void *data,
                                           size_t capacity,
                                           size_t *used)
{
    if (!response || (capacity && !data) || capacity > SIZE_MAX - KB2_FILESYSTEM_RESPONSE_SIZE)
        return -EINVAL;
    return storage_call(owner,
                        request,
                        size,
                        NULL,
                        KB2_FILESYSTEM_RESPONSE_SIZE + capacity,
                        used,
                        1,
                        data,
                        response);
}

static int close_queue(struct owner_queue *queue)
{
    int error = 0;
    if (queue->mapping) {
        error = pacha_munmap(queue->mapping, queue->mapping_size);
        if (error)
            return error;
        queue->mapping = NULL;
    }
    if (queue->vmo_fd >= 16) {
        error = pacha_fd_close(queue->vmo_fd);
        if (error)
            return error;
        queue->vmo_fd = 0;
    }
    free(queue->slots);
    free(queue->owners);
    queue->slots = NULL;
    queue->owners = NULL;
    return 0;
}

static int wait_process(struct filed_storage_owner *owner)
{
    struct pacha_pollfd event = {.fd = owner->launch.process.fd,
                                 .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP};
    return pacha_fd_wait_many(&event, 1, PACHA_FD_WAIT_FOREVER) > 0 ? 0 : -EIO;
}

static int retire_owner(struct filed_storage_owner *owner)
{
    if (owner->launch.process.fd < 16 && owner->launch.thread_fd < 16)
        return 0;
    uint64_t generation = owner->package.identity.generation;
    if (!owner->watch.controller) {
        /* No resource was transferred before WATCH. This is the common
         * launch rollback path, not post-delegation process-only teardown. */
        int error;
        while ((error = gpud_native_launch_abort(&owner->launch, generation)) == -EAGAIN) {
            error = wait_process(owner);
            if (error)
                return error;
        }
        return error;
    }
    owner->started = 0;
    const kb2_action_t *action = kb2_controller_pending_action(owner->controller);
    if (owner->failed) {
        if (action && kb2_action_type(action) == KB2_ACTION_TRANSFER_RESOURCES) {
            if (kb2_controller_complete_action(owner->controller,
                                               generation,
                                               kb2_action_token(action),
                                               KB2_STATUS_HOST_FAILURE,
                                               0,
                                               0) != KB2_STATUS_HOST_FAILURE)
                return -EIO;
        } else if (!action && (kb2_controller_state(owner->controller) == KB2_STATE_RUNNING ||
                               kb2_controller_state(owner->controller) == KB2_STATE_HANDSHAKING)) {
            if (kb2_controller_report_fault(
                    owner->controller, generation, KB2_FAULT_PROTOCOL, EPIPE) != KB2_STATUS_OK)
                return -EIO;
        }
    }
    if (kb2_controller_stop(owner->controller) != KB2_STATUS_OK)
        return -EIO;
    for (;;) {
        action = kb2_controller_pending_action(owner->controller);
        if (!action)
            return kb2_controller_state(owner->controller) == KB2_STATE_IDLE ? 0 : -EIO;
        uint64_t token = kb2_action_token(action);
        kb2_action_type_t type = kb2_action_type(action);
        if (type == KB2_ACTION_QUIESCE_SANDBOX) {
            kb2_status_t status = gpud_lifecycle_quiesce(&owner->lifecycle, token);
            if (status == KB2_STATUS_ACTION_PENDING) {
                int error = wait_process(owner);
                if (error)
                    return error;
            } else if (status != KB2_STATUS_OK) {
                owner->failed = 1;
                if (kb2_controller_stop(owner->controller) != KB2_STATUS_OK)
                    return -EIO;
            }
            continue;
        }
        if (type == KB2_ACTION_TERMINATE_SANDBOX || type == KB2_ACTION_REAP_SANDBOX) {
            kb2_status_t status = gpud_process_action(&owner->watch, generation, token, 9);
            if (status == KB2_STATUS_ACTION_PENDING) {
                int error = wait_process(owner);
                if (error)
                    return error;
                continue;
            }
            if (status != KB2_STATUS_OK)
                return -EIO;
            if (type == KB2_ACTION_REAP_SANDBOX) {
                int error = gpud_native_launch_discard(&owner->launch, generation);
                if (!error)
                    error = gpud_lifecycle_release(&owner->lifecycle);
                if (!error)
                    error = ph_ipc_destroy(&owner->ipc, generation);
                if (error)
                    return error;
            }
            continue;
        }
        if (type == KB2_ACTION_REVOKE_RESOURCES) {
            int error = owner->ram_root
                            ? 0
                            : pacha_capsule_dma_set_enabled((pacha_fd_t)owner->config.device_fd, 0);
            if (error)
                return error;
            if (owner->data.channel.identity.generation)
                kb2_vq_channel_fault(&owner->data.channel.channel);
            if (owner->credentials.channel.identity.generation)
                kb2_vq_channel_fault(&owner->credentials.channel.channel);
            if (owner->temporary && owner->temporary->channel.identity.generation)
                kb2_vq_channel_fault(&owner->temporary->channel.channel);
        } else if (type == KB2_ACTION_RELEASE_RESOURCES) {
            int error = ph_storage_unbind(&owner->package);
            if (error)
                return error;
            owner->device.generation = 0;
        } else
            return -EOPNOTSUPP;
        if (kb2_controller_complete_action(
                owner->controller, generation, token, KB2_STATUS_OK, 0, 0) != KB2_STATUS_OK)
            return -EIO;
    }
}

int filed_storage_owner_destroy(struct filed_storage_owner *owner)
{
    if (!owner)
        return 0;
    /* No transparent restart is possible: Linux owns offsets, mounts and the
     * page cache. Keep every backing object pinned until remote retirement. */
    int error = retire_owner(owner);
    if (error)
        return error;
    error = filed_storage_owner_cancel_shared(owner);
    if (error)
        return error;
    error = close_queue(&owner->data);
    if (!error)
        error = close_queue(&owner->credentials);
    if (!error && owner->temporary)
        error = close_queue(owner->temporary);
    if (error)
        return error;
    free(owner->temporary);
    owner->temporary = NULL;
    error = ph_storage_package_close(&owner->package);
    if (error)
        return error;
    error = ph_bootfs_close(&owner->archive);
    if (error)
        return error;
    kb2_controller_destroy(owner->controller);
    while (owner->clients) {
        struct owner_client_queue *next = owner->clients->next;
        free(owner->clients);
        owner->clients = next;
    }
    free(owner);
    return 0;
}
