/* SPDX-License-Identifier: MIT */
#include "gpu_query.h"
#include "gpu_queue_message.h"
#include "boot.h"
#include "host.h"
#include "device_pci.h"
#include "../gpud/gpu_channel.h"

#include <errno.h>
#include <string.h>

int ph_gpu_query_release_aux(struct ph_gpu_query *query) {
    if (!query)
        return -EINVAL;
    if (!query->aux) {
        query->result = (struct kobox_drm_query_result){0};
        return 0;
    }
    if (query->aux != query->aux_cache && pacha_syscall2(PACHA_VM_SYSCALL_MUNMAP,
                       (uintptr_t)query->aux,
                       query->aux_mapping_size))
        return -EIO;
    query->aux = NULL;
    query->aux_size = 0;
    query->aux_mapping_size = 0;
    query->result = (struct kobox_drm_query_result){0};
    return 0;
}

int ph_gpu_query_destroy_aux(struct ph_gpu_query *query) {
    int result = ph_gpu_query_release_aux(query);
    if (result || !query->aux_cache)
        return result;
    if (pacha_syscall2(PACHA_VM_SYSCALL_MUNMAP,
            (uintptr_t)query->aux_cache, PH_GPU_QUERY_AUX_REUSE_BYTES))
        return -EIO;
    query->aux_cache = NULL;
    return 0;
}

static int allocate_aux(struct ph_gpu_query *query, size_t size) {
    if (query->aux || !size || size > GPUD_GPU_AUX_CAPACITY)
        return -EPROTO;
    const size_t extent = (size + PH_GPU_QUERY_PAGE - 1) &
        ~(size_t)(PH_GPU_QUERY_PAGE - 1);
    if (extent < size)
        return -EPROTO;
    const int reusable = extent <= PH_GPU_QUERY_AUX_REUSE_BYTES;
    const size_t mapping_size = reusable ? PH_GPU_QUERY_AUX_REUSE_BYTES : extent;
    void *mapping = reusable ? query->aux_cache : NULL;
    if (!mapping) {
        long address = pacha_syscall6(PACHA_VM_SYSCALL_MMAP, 0, 0, mapping_size,
            PACHA_PROT_READ | PACHA_PROT_WRITE,
            PACHA_MMAP_PRIVATE | PACHA_MMAP_ANONYMOUS, 0);
        if (address < PH_GPU_QUERY_PAGE)
            return -ENOMEM;
        mapping = (void *)(uintptr_t)address;
        if (reusable)
            query->aux_cache = mapping;
    }
    /* A request must not see bytes left by a previous session. Only the
     * validated extent is exposed to typed dispatch; the peer retains no alias. */
    memset(mapping, 0, extent);
    query->aux = mapping;
    query->aux_size = size;
    query->aux_mapping_size = mapping_size;
    return 0;
}

static int release(void *context) {
    struct ph_gpu_query *query = context;
    int aux_result = ph_gpu_query_release_aux(query);
    int mapping_result = 0;
    if (query->mapping) {
        if (pacha_syscall2(PACHA_VM_SYSCALL_MUNMAP,
                           (uintptr_t)query->mapping,
                           PH_GPU_QUERY_VMO_SIZE))
            mapping_result = -EIO;
        else
            query->mapping = NULL;
    }
    return aux_result ? aux_result : mapping_result;
}

static int stop(void *context) {
    int result = release(context);
    int aux_result = ph_gpu_query_destroy_aux(context);
    return result ? result : aux_result;
}

static int prepare(void *context, struct ph_ipc_packet *packet) {
    struct ph_gpu_query *query = context;
    if (query->mapping || packet->operation != PH_GPU_QUERY_OPERATION ||
        packet->generation != query->generation || !packet->correlation ||
        packet->correlation <= query->correlation || packet->fd_count != 1 ||
        packet->value < KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE || packet->value > PH_GPU_QUERY_REQUEST_BYTES)
        return -EPROTO;
    const struct pacha_ipc_fd *fd = &packet->fds[0];
    struct pacha_fd_info info = {0};
    if (fd->rights != PH_GPU_QUERY_RIGHTS || fd->flags != PACHA_FD_FLAG_CLOEXEC || fd->transfer_flags)
        return -EACCES;
    if (pacha_syscall2(PACHA_FD_SYSCALL_GET_INFO, fd->fd, (uintptr_t)&info)) return -EIO;
    if (info.kind != PACHA_FD_KIND_VMO || info.size != PH_GPU_QUERY_VMO_SIZE ||
        info.rights != PH_GPU_QUERY_RIGHTS || info.flags != PACHA_FD_FLAG_CLOEXEC) return -EACCES;
    long address = pacha_syscall6(PACHA_VM_SYSCALL_MMAP, fd->fd, 0, PH_GPU_QUERY_VMO_SIZE,
        PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
    if (address <= 0) return -ENOMEM;
    query->mapping = (void *)(uintptr_t)address;
    /* Snapshot first, then validate only private bytes. The sender may still
     * own a writable VMO alias; no peer memory is read during Linux dispatch. */
    memcpy(query->request, query->mapping, packet->value);
    int result = ph_gpu_query_prepare_snapshot(query, packet->value,
        packet->correlation, KB2_GPU_QUEUE_EXECUTION);
    if (!result && query->plan.aux_input) {
        ph_gpu_query_release_aux(query);
        return -EOPNOTSUPP;
    }
    return result;
}

int ph_gpu_query_prepare_snapshot(struct ph_gpu_query *query, size_t size,
    uint64_t expected_correlation, uint32_t queue_class) {
    if (!query || query->aux ||
        size < KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE || size > sizeof(query->request))
        return -EPROTO;
    memset(query->reply, 0, sizeof(query->reply));
    query->result = (struct kobox_drm_query_result){0};
    query->terminal_after_completion = 0;
    kb2_protocol_message_envelope_t envelope;
    if (kb2_protocol_message_envelope_decode(query->request, size, &envelope) ||
        envelope.protocol_id != KB2_GPU_PROTOCOL_ID || envelope.opcode != KB2_GPU_OPCODE_COMMAND ||
        envelope.flags || envelope.generation != query->generation ||
        !envelope.correlation_id || envelope.correlation_id <= query->correlation ||
        (expected_correlation && envelope.correlation_id != expected_correlation) ||
        envelope.payload_length != size - KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE) return -EPROTO;
    const kb2_gpu_region_t region = {.region_id = PH_GPU_QUERY_OUTPUT_REGION,
        .rights = KB2_GPU_SPAN_RIGHT_READ | KB2_GPU_SPAN_RIGHT_WRITE,
        .length = GPUD_GPU_AUX_CAPACITY};
    int result = kobox_drm_query_prepare_profile(&query->plan, query->generation,
        query->session_id, query->profile_kind, queue_class,
        query->request + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE,
        envelope.payload_length, &region);
    if (result) return result;
    if (query->plan.output_size > sizeof(query->output))
        return -EPROTO;
    /* The single-VMO transport publishes its full output page. Ring requests
     * expose only the output range described by the validated plan. */
    size_t output_bytes = query->mapping ? sizeof(query->output) : query->plan.output_size;
    if (output_bytes)
        memset(query->output, 0, output_bytes);
    query->plan.fence_correlation = envelope.correlation_id;
    if (query->plan.aux_size) {
        result = allocate_aux(query, query->plan.aux_size);
        if (result)
            return result;
    }
    query->correlation = envelope.correlation_id;
    return 0;
}

int ph_gpu_query_dispatch(struct ph_gpu_query *query,
                          struct kobox_linux_drm_service *service,
                          uint64_t file_cookie,
                          struct kobox_linux_drm_file *file) {
    const int mode_map =
        query->plan.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        query->plan.command_id == KB2_GPU_DRM_MODE_COMMAND_MAP_DUMB;
    const int i915_map = query->plan.command_set_id == KB2_GPU_DRM_I915_SET_ID &&
        query->plan.command_id == KB2_GPU_DRM_I915_COMMAND_GEM_MMAP_OFFSET;
    const int map = mode_map || i915_map ||
        (query->plan.command_set_id == KB2_GPU_DRM_VIRTGPU_SET_ID &&
         query->plan.command_id == KB2_GPU_DRM_VIRTGPU_COMMAND_MAP) ||
        (query->plan.command_set_id == KB2_GPU_DRM_AMDGPU_SET_ID &&
         query->plan.command_id == KB2_GPU_DRM_AMDGPU_COMMAND_GEM_MMAP);
    const int prime_export =
        query->plan.command_set_id == KB2_GPU_DRM_CORE_SET_ID &&
        query->plan.command_id ==
            KB2_GPU_DRM_CORE_COMMAND_PRIME_HANDLE_TO_ATTACHMENT;
    if (map || prime_export) {
        struct kobox_linux_virtgpu_resource_info resource = {
            .bo_handle = map ? query->plan.mapping_handle : query->plan.prime_handle,
        };
        size_t page_count = 1;
        if (query->profile_kind != KB2_GPU_PROFILE_VIRGL) {
            uint64_t length = 0;
            int found = query->api.gem_size(file, resource.bo_handle, &length);
            if (found || !length || length % PH_PAGE_SIZE) {
                ph_boot_log_gpu_map_failure(1,
                    found ? found : -EPROTO, resource.bo_handle, length);
                return found ? found : -EPROTO;
            }
            page_count = length / PH_PAGE_SIZE;
        } else if (!query->api.virtgpu_resource_info(file, &resource)) {
            if (!resource.size || resource.size % PH_PAGE_SIZE)
                return -EPROTO;
            page_count = resource.size / PH_PAGE_SIZE;
        }
        size_t capacity = GPUD_GPU_AUX_CAPACITY / sizeof(uint64_t);
        if (page_count > capacity)
            page_count = capacity;
        size_t bytes = page_count * sizeof(uint64_t);
        int error = allocate_aux(query, bytes);
        if (error) {
            if (query->profile_kind != KB2_GPU_PROFILE_VIRGL)
                ph_boot_log_gpu_map_failure(2, error,
                    resource.bo_handle, bytes);
            return error;
        }
        query->plan.mapping_page_capacity = page_count;
        query->plan.aux_size = bytes;
    }
    size_t size = 0;
    int result = kobox_drm_query_execute_service(&query->plan, &query->api,
        service, file_cookie, file,
        query->output, sizeof(query->output), query->aux, query->aux_size,
        query->reply + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE,
        sizeof(query->reply) - KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE, &size,
        &query->result);
    if (result) {
        if (query->profile_kind != KB2_GPU_PROFILE_VIRGL && map)
            ph_boot_log_gpu_map_failure(3, result,
                query->plan.mapping_handle, query->plan.aux_size);
        return result;
    }
    if(query->result.sync_file_token) {
        kb2_gpu_attachment_completion_t exported;
        if(query->result.mapping_id ||
            query->result.attachment_class!=KB2_GPU_ATTACHMENT_SYNC_FILE ||
            kb2_gpu_attachment_completion_decode(query->reply+KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE,
                size,query->session_id,query->generation,&exported) ||
            exported.attachment.object_class!=KB2_GPU_ATTACHMENT_SYNC_FILE ||
            exported.attachment.exchange_id!=query->result.sync_file_token ||
            exported.attachment.rights!=KB2_GPU_SPAN_RIGHT_READ ||
            exported.argument_id!=2 || exported.attachment.role!=1 ||
            exported.attachment.ownership!=KB2_GPU_ATTACHMENT_MOVE) return -EPROTO;
    }
    if (query->result.mapping_id &&
        query->result.attachment_class == KB2_GPU_ATTACHMENT_MEMORY) {
        kb2_gpu_virtgpu_map_completion_t completion;
        kb2_protocol_status_t decoded = i915_map ?
            kb2_gpu_i915_map_completion_decode(
                query->reply + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE,size,
                query->session_id,query->generation,&completion) :
            query->plan.command_set_id == KB2_GPU_DRM_AMDGPU_SET_ID ?
            kb2_gpu_amdgpu_map_completion_decode(
                query->reply + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE, size,
                query->session_id, query->generation, &completion) :
            mode_map ?
            kb2_gpu_mode_map_completion_decode(
                query->reply + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE, size,
                query->session_id, query->generation, &completion) :
            kb2_gpu_virtgpu_map_completion_decode(
                query->reply + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE, size,
                query->session_id, query->generation, &completion);
        if (decoded ||
            completion.mapping_id != query->result.mapping_id ||
            completion.length != query->result.mapping_length ||
            completion.rights != query->result.mapping_rights) {
            if (query->plan.command_set_id == KB2_GPU_DRM_AMDGPU_SET_ID)
                ph_boot_log_gpu_map_failure(4, -EPROTO,
                    query->plan.mapping_handle,
                    query->result.mapping_length);
            return -EPROTO;
        }
    } else if (query->result.mapping_id &&
               query->result.attachment_class == KB2_GPU_ATTACHMENT_DMA_BUF) {
        kb2_gpu_attachment_completion_t completion;
        if (kb2_gpu_attachment_completion_decode(
                query->reply + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE,
                size, query->session_id, query->generation, &completion) ||
            completion.argument_id !=
                KB2_GPU_DRM_CORE_COMMAND_PRIME_HANDLE_TO_ATTACHMENT_COMPLETION_ATTACHMENT_DMA_BUFFER_ARGUMENT_ID ||
            completion.attachment.object_class != KB2_GPU_ATTACHMENT_DMA_BUF ||
            completion.attachment.exchange_id != query->result.mapping_id ||
            completion.attachment.rights != query->result.mapping_rights ||
            completion.attachment.role !=
                KB2_GPU_DRM_CORE_COMMAND_PRIME_HANDLE_TO_ATTACHMENT_COMPLETION_ATTACHMENT_DMA_BUFFER_ROLE ||
            completion.attachment.ownership != KB2_GPU_ATTACHMENT_MOVE)
            return -EPROTO;
    } else if (query->result.mapping_id) {
        return -EPROTO;
    } else {
        kb2_gpu_inline_completion_t completion;
        if (kb2_gpu_inline_completion_decode(
                query->reply + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE,
                size, query->session_id, &completion))
            return -EPROTO;
        if (completion.status == KB2_GPU_STATUS_DEVICE_LOST ||
            completion.status == KB2_GPU_STATUS_SESSION_LOST)
            query->terminal_after_completion = -ENODEV;
    }
    kb2_protocol_message_envelope_t envelope = {.protocol_id = KB2_GPU_PROTOCOL_ID,
        .opcode = KB2_GPU_OPCODE_COMMAND, .generation = query->generation,
        .correlation_id = query->correlation, .payload_length = size};
    query->reply_size = KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE + size;
    return kb2_protocol_message_envelope_encode(query->reply, query->reply_size, &envelope) ?
        -EPROTO : 0;
}

static int dispatch(void *context, void *linux_file) {
    return ph_gpu_query_dispatch(context, NULL, 0, linux_file);
}

/* PAGE_VIEW admission can fail because another DMA/native allocation used
 * the last FD slot. Grow only when the table proves full, and retry once;
 * a real memory refusal with free slots must remain an error. */
static int export_fd_headroom(void) {
    struct pacha_fd_table_info info = {0};
    if (pacha_syscall2(PACHA_FD_SYSCALL_TABLE, 0, (uintptr_t)&info) || info.free_slots ||
        info.capacity >= info.maximum || info.maximum > PACHA_THREAD_SELF_FD)
        return 0;
    uint64_t extra = info.maximum - info.capacity;
    if (extra > 256)
        extra = 256;
    uint64_t wanted = info.capacity + extra;
    return !pacha_syscall2(PACHA_FD_SYSCALL_TABLE, wanted, (uintptr_t)&info) &&
           info.capacity >= wanted && info.free_slots;
}
int ph_gpu_query_publish_attachment(struct ph_gpu_query *query,
                                    struct ph_ipc *ipc) {
    if (!query || !ipc)
        return -EINVAL;
    if (!query->result.mapping_id)
        return 0;
    if (query->result.attachment_class != KB2_GPU_ATTACHMENT_MEMORY &&
        query->result.attachment_class != KB2_GPU_ATTACHMENT_DMA_BUF)
        return -EPROTO;
    if (!query->aux || !query->result.mapping_page_count ||
        query->result.mapping_page_count > query->plan.mapping_page_capacity ||
        query->result.mapping_length !=
            query->result.mapping_page_count * PH_PAGE_SIZE)
        return -EPROTO;
    uint64_t *pages = query->aux;
    uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_DUP |
        PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_REVOKE;
    if (query->result.mapping_rights & KB2_GPU_SPAN_RIGHT_READ)
        rights |= PACHA_FD_RIGHT_MAP_READ;
    if (query->result.mapping_rights & KB2_GPU_SPAN_RIGHT_WRITE)
        rights |= PACHA_FD_RIGHT_MAP_WRITE;
    long native_fd;
    if (query->result.mapping_backing_kind == KOBOX_DRM_BACKING_DEVICE) {
        unsigned int protection = 0;
        if (rights & PACHA_FD_RIGHT_MAP_READ) protection |= KOBOX_LINUX_MEMORY_READ;
        if (rights & PACHA_FD_RIGHT_MAP_WRITE) protection |= KOBOX_LINUX_MEMORY_WRITE;
        const uint32_t cache = query->result.mapping_cache_policy;
        if (cache != KOBOX_DRM_CACHE_WC && cache != KOBOX_DRM_CACHE_UC)
            return -EPROTO;
        native_fd = ph_pci_export_pages(query->pci, pages,
            query->result.mapping_page_count, protection,
            cache == KOBOX_DRM_CACHE_WC ? KOBOX_MMIO_WC : KOBOX_MMIO_UC);
    } else if (query->result.mapping_backing_kind == KOBOX_DRM_BACKING_RAM) {
        const uint32_t cache = query->result.mapping_cache_policy;
        if (cache != KOBOX_DRM_CACHE_WB && cache != KOBOX_DRM_CACHE_WC)
            return -EPROTO;
        /* Native PAGE_VIEW maps the parent's actual physical cache policy;
         * it must not create an independent WB alias of TTM's WC pages. */
        for (uint64_t index = 0; index < query->result.mapping_page_count; ++index)
            if (pages[index] >= ph_core.ram_size / PH_PAGE_SIZE) return -EPROTO;
        native_fd = pacha_syscall5(PACHA_FD_SYSCALL_VMO_CREATE_PAGE_VIEW,
            (uint64_t)ph_core.ram_fd, (uintptr_t)pages,
            query->result.mapping_page_count, rights, PACHA_FD_FLAG_CLOEXEC);
        if (native_fd == PACHA_SYSCALL_ERR_ALLOC && export_fd_headroom())
            native_fd = pacha_syscall5(
                PACHA_FD_SYSCALL_VMO_CREATE_PAGE_VIEW, (uint64_t)ph_core.ram_fd, (uintptr_t)pages,
                query->result.mapping_page_count, rights, PACHA_FD_FLAG_CLOEXEC);
        if (native_fd < 16)
            ph_boot_log_gpu_page_view_failure(native_fd,
                (uint64_t)ph_core.ram_fd, rights, cache,
                query->result.mapping_page_count, pages[0],
                pages[query->result.mapping_page_count / 2],
                pages[query->result.mapping_page_count - 1]);
    } else {
        return -EPROTO;
    }
    if (native_fd < 16) {
        ph_boot_log_gpu_map_failure(5, (pacha_fd_t)native_fd,
            query->plan.mapping_handle, query->result.mapping_length);
        switch (native_fd) {
        case PACHA_SYSCALL_ERR_NOT_READY:
        case PACHA_SYSCALL_ERR_EMPTY:
            return -EAGAIN;
        case PACHA_SYSCALL_ERR_ALLOC:
            return -ENOMEM;
        case PACHA_SYSCALL_ERR_MAP:
            return -EIO;
        case PACHA_SYSCALL_ERR_CLOSED:
            return -EBADF;
        default:
            return -EINVAL;
        }
    }
    pacha_fd_t fd = (pacha_fd_t)native_fd;
    struct ph_ipc_packet packet = {
        .operation = query->result.attachment_class == KB2_GPU_ATTACHMENT_MEMORY ?
            PH_GPU_MAPPING_ATTACHMENT : PH_GPU_DMA_BUF_ATTACHMENT,
        .generation = query->generation,
        .correlation = query->correlation,
        .value = query->result.mapping_id,
        .fd_count = 1,
        .fds = {{.fd = (uint64_t)fd, .rights = rights,
                 .flags = PACHA_FD_FLAG_CLOEXEC}},
    };
    int result = ph_ipc_send(ipc, &packet);
    int closed = pacha_syscall1(PACHA_FD_SYSCALL_CLOSE,
        (uint64_t)fd) ? -EIO : 0;
    return result ? result : closed;
}

int ph_gpu_query_attachment_error(struct ph_gpu_query *q, int error,
                                  struct kobox_linux_drm_service *owner,
                                  int (*unmap)(struct kobox_linux_drm_service *, uint64_t)) {
    uint32_t status = error == -ENOMEM                         ? KB2_GPU_STATUS_NO_MEMORY
                      : (error == -EMFILE || error == -ENOSPC) ? KB2_GPU_STATUS_LIMIT
                      : error == -EAGAIN                       ? KB2_GPU_STATUS_RETRY
                                                               : 0;
    if (!q || !status || !q->result.mapping_id || !owner || !unmap)
        return error;
    int rc = unmap(owner, q->result.mapping_id);
    if (rc)
        return rc;
    /* The unmapped pin and failed native export never escaped. Do not expose
     * stale map IDs, output regions, or an attachment on this error reply. */
    memset(&q->result, 0, sizeof(q->result));
    memset(q->output, 0, sizeof(q->output));
    kb2_gpu_inline_completion_t completion = {.session_id = q->session_id, .status = status};
    size_t size;
    if (kb2_gpu_inline_completion_encode(q->reply + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE,
                                         sizeof(q->reply) - KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE,
                                         &size, &completion))
        return -EPROTO;
    kb2_protocol_message_envelope_t e = {.protocol_id = KB2_GPU_PROTOCOL_ID,
                                         .opcode = KB2_GPU_OPCODE_COMMAND,
                                         .generation = q->generation,
                                         .correlation_id = q->correlation,
                                         .payload_length = size};
    q->reply_size = KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE + size;
    return kb2_protocol_message_envelope_encode(q->reply, q->reply_size, &e) ? -EPROTO : 0;
}

static int complete(void *context, struct ph_ipc *ipc) {
    struct ph_gpu_query *query = context;
    if (!query->mapping || !query->reply_size) return -EPROTO;
    int result = ph_gpu_query_publish_attachment(query, ipc);
    if (result) return result;
    memcpy((unsigned char *)query->mapping + PH_GPU_QUERY_OUTPUT_OFFSET,
        query->output, sizeof(query->output));
    memcpy((unsigned char *)query->mapping + PH_GPU_QUERY_REPLY_OFFSET,
        query->reply, query->reply_size);
    struct ph_ipc_packet packet = {.operation = PH_GPU_QUERY_OPERATION,
        .generation = query->generation, .correlation = query->correlation, .value = query->reply_size};
    result = ph_ipc_send(ipc, &packet);
    /* Publish the accepted request's failure before ending admission. A lost
     * render device must not remain available for another query in this generation. */
    return result ? result : query->terminal_after_completion;
}

int ph_gpu_query_init_profile(struct ph_gpu_query *query, uint64_t generation,
    uint64_t session_id, uint32_t profile_kind,
    struct ph_lifecycle_service *service) {
    if (!query || query->generation || !generation || !service ||
        (profile_kind != KB2_GPU_PROFILE_VIRGL &&
         profile_kind != KB2_GPU_PROFILE_AMDGPU &&
         profile_kind != KB2_GPU_PROFILE_I915)) return -EINVAL;
    struct kobox_drm_query_api api = {0};
    void *symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_version");
    if (profile_kind == KB2_GPU_PROFILE_I915) {
        void *intel=ph_image_lookup(&ph_core,"kobox_linux_drm_i915_execbuffer");
        if(!intel) return -EINVAL;
        memcpy(&api.i915_execbuffer,&intel,sizeof(api.i915_execbuffer));
        intel=ph_image_lookup(&ph_core,"kobox_linux_drm_i915_context");
        if(!intel) return -EINVAL;
        memcpy(&api.i915_context,&intel,sizeof(api.i915_context));
        intel = ph_image_lookup(&ph_core, "kobox_linux_drm_i915_bo");
        if (!intel) return -EINVAL;
        memcpy(&api.i915_bo, &intel, sizeof(api.i915_bo));
        intel = ph_image_lookup(&ph_core, "kobox_linux_drm_i915_get_aperture");
        if (!intel) return -EINVAL;
        memcpy(&api.i915_get_aperture, &intel, sizeof(api.i915_get_aperture));
        intel = ph_image_lookup(&ph_core, "kobox_linux_drm_i915_context_getparam");
        if (!intel) return -EINVAL;
        memcpy(&api.i915_context_getparam, &intel, sizeof(api.i915_context_getparam));
        intel = ph_image_lookup(&ph_core, "kobox_linux_drm_i915_getparam");
        if (!intel) return -ENOENT;
        memcpy(&api.i915_getparam, &intel, sizeof(api.i915_getparam));
        intel = ph_image_lookup(&ph_core, "kobox_linux_drm_i915_query");
        if (!intel) return -ENOENT;
        memcpy(&api.i915_query, &intel, sizeof(api.i915_query));
    }
    if (!symbol) return -ENOENT;
    memcpy(&api.version, &symbol, sizeof(api.version));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_get_cap");
    if (!symbol) return -ENOENT;
    memcpy(&api.get_cap, &symbol, sizeof(api.get_cap));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_amdgpu_info");
    if (!symbol) return -ENOENT;
    memcpy(&api.amdgpu_info, &symbol,
        sizeof(api.amdgpu_info));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_amdgpu_simple");
    if (!symbol) return -ENOENT;
    memcpy(&api.amdgpu_simple, &symbol, sizeof(api.amdgpu_simple));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_gem_size");
    if (!symbol) return -ENOENT;
    memcpy(&api.gem_size, &symbol, sizeof(api.gem_size));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_amdgpu_mmap_validate");
    if (!symbol) return -ENOENT;
    memcpy(&api.amdgpu_mmap_validate, &symbol,
        sizeof(api.amdgpu_mmap_validate));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_amdgpu_cs");
    if (!symbol) return -ENOENT;
    memcpy(&api.amdgpu_cs, &symbol, sizeof(api.amdgpu_cs));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_set_client_cap");
    if (!symbol) return -ENOENT;
    memcpy(&api.set_client_cap, &symbol, sizeof(api.set_client_cap));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_master");
    if (!symbol) return -ENOENT;
    memcpy(&api.master, &symbol, sizeof(api.master));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_get_magic");
    if (!symbol) return -ENOENT;
    memcpy(&api.get_magic, &symbol, sizeof(api.get_magic));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_get_client");
    if (!symbol) return -ENOENT;
    memcpy(&api.get_client, &symbol, sizeof(api.get_client));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_auth_magic");
    if (!symbol) return -ENOENT;
    memcpy(&api.auth_magic, &symbol, sizeof(api.auth_magic));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_wait_vblank");
    if (!symbol) return -ENOENT;
    memcpy(&api.wait_vblank, &symbol, sizeof(api.wait_vblank));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_crtc_get_sequence");
    if (!symbol) return -ENOENT;
    memcpy(&api.crtc_get_sequence, &symbol, sizeof(api.crtc_get_sequence));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_crtc_queue_sequence");
    if (!symbol) return -ENOENT;
    memcpy(&api.crtc_queue_sequence, &symbol, sizeof(api.crtc_queue_sequence));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_resources");
    if (!symbol) return -ENOENT;
    memcpy(&api.resources, &symbol, sizeof(api.resources));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_connector");
    if (!symbol) return -ENOENT;
    memcpy(&api.connector, &symbol, sizeof(api.connector));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_encoder");
    if (!symbol) return -ENOENT;
    memcpy(&api.encoder, &symbol, sizeof(api.encoder));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_get_crtc");
    if (!symbol) return -ENOENT;
    memcpy(&api.get_crtc, &symbol, sizeof(api.get_crtc));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_set_crtc");
    if (!symbol) return -ENOENT;
    memcpy(&api.set_crtc, &symbol, sizeof(api.set_crtc));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_page_flip");
    if (!symbol) return -ENOENT;
    memcpy(&api.page_flip, &symbol, sizeof(api.page_flip));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_cursor");
    if (!symbol) return -ENOENT;
    memcpy(&api.cursor, &symbol, sizeof(api.cursor));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_dirty_fb");
    if (!symbol) return -ENOENT;
    memcpy(&api.dirty_fb, &symbol, sizeof(api.dirty_fb));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_create_dumb");
    if (!symbol) return -ENOENT;
    memcpy(&api.create_dumb, &symbol, sizeof(api.create_dumb));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_add_fb");
    if (!symbol) return -ENOENT;
    memcpy(&api.add_fb, &symbol, sizeof(api.add_fb));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_close_fb");
    if (!symbol) return -ENOENT;
    memcpy(&api.close_fb, &symbol, sizeof(api.close_fb));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_remove_fb");
    if (!symbol) return -ENOENT;
    memcpy(&api.remove_fb, &symbol, sizeof(api.remove_fb));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_destroy_dumb");
    if (!symbol) return -ENOENT;
    memcpy(&api.destroy_dumb, &symbol, sizeof(api.destroy_dumb));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_set_property");
    if (!symbol) return -ENOENT;
    memcpy(&api.set_property, &symbol, sizeof(api.set_property));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_get_fb");
    if (!symbol) return -ENOENT;
    memcpy(&api.get_fb, &symbol, sizeof(api.get_fb));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_get_fb2");
    if (!symbol) return -ENOENT;
    memcpy(&api.get_fb2, &symbol, sizeof(api.get_fb2));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_set_plane");
    if (!symbol) return -ENOENT;
    memcpy(&api.set_plane, &symbol, sizeof(api.set_plane));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_gamma");
    if (!symbol) return -ENOENT;
    memcpy(&api.gamma, &symbol, sizeof(api.gamma));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_add_fb2");
    if (!symbol) return -ENOENT;
    memcpy(&api.add_fb2, &symbol, sizeof(api.add_fb2));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_object_properties");
    if (!symbol) return -ENOENT;
    memcpy(&api.object_properties, &symbol, sizeof(api.object_properties));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_plane_resources");
    if (!symbol) return -ENOENT;
    memcpy(&api.plane_resources, &symbol, sizeof(api.plane_resources));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_plane");
    if (!symbol) return -ENOENT;
    memcpy(&api.plane, &symbol, sizeof(api.plane));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_property");
    if (!symbol) return -ENOENT;
    memcpy(&api.property, &symbol, sizeof(api.property));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_property_blob");
    if (!symbol) return -ENOENT;
    memcpy(&api.property_blob, &symbol, sizeof(api.property_blob));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_create_property_blob");
    if (!symbol) return -ENOENT;
    memcpy(&api.create_property_blob, &symbol, sizeof(api.create_property_blob));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_destroy_property_blob");
    if (!symbol) return -ENOENT;
    memcpy(&api.destroy_property_blob, &symbol, sizeof(api.destroy_property_blob));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_atomic");
    if (!symbol) return -ENOENT;
    memcpy(&api.atomic, &symbol, sizeof(api.atomic));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_poll_events");
    if (!symbol) return -ENOENT;
    memcpy(&api.poll_events, &symbol, sizeof(api.poll_events));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_read_events");
    if (!symbol) return -ENOENT;
    memcpy(&api.read_events, &symbol, sizeof(api.read_events));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_gem_close");
    if (!symbol) return -ENOENT;
    memcpy(&api.gem_close, &symbol, sizeof(api.gem_close));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_service_prime_export");
    if (!symbol) return -ENOENT;
    memcpy(&api.prime_export, &symbol, sizeof(api.prime_export));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_service_prime_cpu_sync");
    if (!symbol) return -ENOENT;
    memcpy(&api.prime_cpu_sync, &symbol, sizeof(api.prime_cpu_sync));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_service_prime_import");
    if (!symbol) return -ENOENT;
    memcpy(&api.prime_import, &symbol, sizeof(api.prime_import));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_syncobj_create");
    if (!symbol) return -ENOENT;
    memcpy(&api.syncobj_create, &symbol, sizeof(api.syncobj_create));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_syncobj_destroy");
    if (!symbol) return -ENOENT;
    memcpy(&api.syncobj_destroy, &symbol, sizeof(api.syncobj_destroy));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_syncobj_wait");
    if (!symbol) return -ENOENT;
    memcpy(&api.syncobj_wait, &symbol, sizeof(api.syncobj_wait));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_syncobj_array");
    if (!symbol) return -ENOENT;
    memcpy(&api.syncobj_array, &symbol, sizeof(api.syncobj_array));
    if (profile_kind == KB2_GPU_PROFILE_VIRGL) {
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_virtgpu_getparam");
    if (!symbol) return -ENOENT;
    memcpy(&api.virtgpu_getparam, &symbol, sizeof(api.virtgpu_getparam));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_virtgpu_get_caps");
    if (!symbol) return -ENOENT;
    memcpy(&api.virtgpu_get_caps, &symbol, sizeof(api.virtgpu_get_caps));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_virtgpu_context_init");
    if (!symbol) return -ENOENT;
    memcpy(&api.virtgpu_context_init, &symbol, sizeof(api.virtgpu_context_init));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_service_execbuffer");
    if (!symbol) return -ENOENT;
    memcpy(&api.virtgpu_execbuffer, &symbol, sizeof(api.virtgpu_execbuffer));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_virtgpu_resource_create");
    if (!symbol) return -ENOENT;
    memcpy(&api.virtgpu_resource_create, &symbol, sizeof(api.virtgpu_resource_create));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_virtgpu_resource_info");
    if (!symbol) return -ENOENT;
    memcpy(&api.virtgpu_resource_info, &symbol, sizeof(api.virtgpu_resource_info));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_virtgpu_transfer");
    if (!symbol) return -ENOENT;
    memcpy(&api.virtgpu_transfer, &symbol, sizeof(api.virtgpu_transfer));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_virtgpu_wait");
    if (!symbol) return -ENOENT;
    memcpy(&api.virtgpu_wait, &symbol, sizeof(api.virtgpu_wait));
    }
    if(profile_kind==KB2_GPU_PROFILE_I915) {
        symbol=ph_image_lookup(&ph_core,"kobox_linux_drm_service_i915_map");
        if(!symbol) return -ENOENT;
        memcpy(&api.i915_map,&symbol,sizeof(api.i915_map));
    }
    symbol=ph_image_lookup(&ph_core,"kobox_linux_drm_service_syncobj_export_file");
    if(!symbol) return -ENOENT;
    memcpy(&api.syncobj_export_file,&symbol,sizeof(api.syncobj_export_file));
    symbol=ph_image_lookup(&ph_core,"kobox_linux_drm_service_syncobj_import_file");
    if(!symbol) return -ENOENT;
    memcpy(&api.syncobj_import_file,&symbol,sizeof(api.syncobj_import_file));
    symbol=ph_image_lookup(&ph_core,"kobox_linux_drm_service_prime_export_file");
    if(!symbol) return -ENOENT;
    memcpy(&api.prime_export_file,&symbol,sizeof(api.prime_export_file));
    symbol=ph_image_lookup(&ph_core,"kobox_linux_drm_service_prime_import_file");
    if(!symbol) return -ENOENT;
    memcpy(&api.prime_import_file,&symbol,sizeof(api.prime_import_file));
    symbol=ph_image_lookup(&ph_core,"kobox_linux_drm_service_release_sync_file");
    if(!symbol) return -ENOENT;
    memcpy(&api.release_sync_file,&symbol,sizeof(api.release_sync_file));
    symbol=ph_image_lookup(&ph_core,"kobox_linux_drm_i915_create_ext");
    if(!symbol) return -ENOENT;
    memcpy(&api.i915_create_ext,&symbol,sizeof(api.i915_create_ext));
    symbol = ph_image_lookup(&ph_core, "kobox_linux_drm_service_map");
    if (!symbol) return -ENOENT;
    memcpy(&api.virtgpu_map, &symbol, sizeof(api.virtgpu_map));
    memset(query, 0, sizeof(*query));
    query->generation = generation;
    query->session_id = session_id;
    query->profile_kind = profile_kind;
    query->api = api;
    *service = (struct ph_lifecycle_service){.context = query,
        .prepare = prepare, .dispatch = dispatch, .complete = complete, .release = release,
        .stop = stop};
    return 0;
}

int ph_gpu_query_init(struct ph_gpu_query *query, uint64_t generation,
    uint64_t session_id, struct ph_lifecycle_service *service) {
    return ph_gpu_query_init_profile(query, generation, session_id,
        KB2_GPU_PROFILE_VIRGL, service);
}
