/* SPDX-License-Identifier: MIT */
/* LPR、Pager、デバイス向けの管理プロトコル。権限判定は通常のファイル要求と共有する。 */
#include "authority.h"
#include "filed/exec.h"
#include "filed/exec_linux_lpr.h"
#include "filed/ipc_protocol.h"
#include "filed/inline_control.h"
#include "filed/client_rights.h"
#include "filed/storage_owner.h"
#include "filed/payload.h"
#include "filed/pager.h"
#include "pacha/ipc.h"
#include "../../../audiod/include/audiod/protocol.h"
#include "pacha/syscall.h"
#include "pacha/trace.h"
#include "../../../kobox2_owner/fs_channel.h"
#include "filed/unix_path.h"
#include <kobox2/virtqueue_x86_64.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef FILED_INTERNAL_MICROBENCH
#include "../../tests/internal_microbench_clock.h"
#endif
#ifdef PH_FS_CHANNEL_PROFILE
#include "../../tests/ring_profile.h"
#endif

struct filed_session {
    struct filed_session *next;
    struct filed_client *client;
    struct ph_fs_channel_config config;
    pacha_fd_t vmo_fd, doorbell_fd;
    int attached, remote_released, detaching;
};

struct filed_lease {
    struct filed_lease *next;
    uint64_t id, handle, client;
    pacha_fd_t fd;
};

static int relay(filed_runtime_t *rt,
                 const kb2_fs_request_t *input,
                 const uint8_t *bytes,
                 size_t size,
                 uint8_t *output,
                 size_t capacity,
                 size_t *used)
{
    /* Ordinary authenticated clients own a direct sandbox queue. The native
     * manager still uses this private backend for bootstrap/control work. */
    if (rt->actor)
        return -EPERM;
    uint8_t *copy = malloc(size);
    if (!copy)
        return -ENOMEM;
    memcpy(copy, bytes, size);
    kb2_fs_request_t request = *input;
    request.generation = rt->storage_generation;
    request.client = rt->actor ? rt->actor->id : 1;
    request.credential_generation = rt->actor ? rt->actor->credential_generation : 1;
    request.capabilities = 0;
    request.groups = (kb2_fs_span_t){0};
    if (rt->request_sequence == UINT64_MAX) {
        free(copy);
        return -EOVERFLOW;
    }
    request.sequence = __atomic_add_fetch(&rt->request_sequence, 1, __ATOMIC_RELAXED);
    int status = kb2_fs_request_encode(copy, KB2_FILESYSTEM_REQUEST_SIZE, size, &request);
    if (!status)
        status = filed_storage_exchange(rt, copy, size, output, capacity, used);
    kb2_fs_response_t response;
    if (!status && (kb2_fs_response_decode(output, *used, &response) ||
                    !kb2_fs_response_matches(&response, &request)))
        status = -EPROTO;
    if (!status) {
        response.generation = input->generation;
        response.sequence = input->sequence;
        status = kb2_fs_response_encode(output, capacity, &response);
    }
    free(copy);
    return status;
}

static int make_file_vmo(filed_runtime_t *rt,
                         const kb2_fs_request_t *r,
                         kb2_fs_response_t *response,
                         pacha_fd_t *fd)
{
    if (r->flags & ~(uint64_t)(FILED_FILE_VMO_WRITE | FILED_FILE_VMO_EXEC) || r->offset < 0 ||
        !r->length || r->length > SIZE_MAX - 4095)
        return -EINVAL;
    if (r->length > INT64_MAX)
        return -EOVERFLOW;
    if (r->flags & FILED_FILE_VMO_EXEC) {
        int status = filed_storage_executable_mapping(rt, r->handle);
        if (status)
            return status;
    }
    filed_storage_stat_t stat;
#ifdef FILED_INTERNAL_MICROBENCH
    uint64_t bench_stage = filed_bench_collect ? filed_bench_tsc() : 0;
#endif
    int status = filed_storage_snapshot_stat(rt, r->handle, &stat);
    if (status) {
        fprintf(stderr,
                "[filed] FILE_VMO snapshot stat handle=%llu status=%d\n",
                (unsigned long long)r->handle,
                status);
        return status;
    }
    if ((stat.mode & 0170000) != 0100000)
        return -ENODEV;
    uint64_t length = r->length;
    if ((uint64_t)r->offset > stat.size)
        return -EINVAL;
    if (length > stat.size - (uint64_t)r->offset)
        length = stat.size - (uint64_t)r->offset;
    if (!length)
        return -EINVAL;
    size_t mapped = ((size_t)r->length + 4095) & ~(size_t)4095;
    uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER |
                      PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE;
    /* The private cache owner can prepare future checked EXEC requests.
     * Reply attenuation independently grants EXEC only after this call's
     * mount check; no writable capability ever leaves filed. */
    rights |= PACHA_FD_RIGHT_MAP_EXEC;
    filed_snapshot_cache_observe(&rt->snapshots, rt->storage_generation, &stat);
    uint64_t client_rights =
        rights & ~(uint64_t)(PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_MAP_EXEC);
    if (r->flags & FILED_FILE_VMO_EXEC)
        client_rights |= PACHA_FD_RIGHT_MAP_EXEC;
    /* Unaligned requests retain their exact zero-tail copy semantics. */
    int reusable = !(r->offset & 4095) &&
                   (!(r->length & 4095) || r->length >= stat.size - (uint64_t)r->offset);
    if (!reusable)
        stat.snapshot_valid = 0;
    uint64_t vmo_offset = 0;
    int cached_pager = 0;
    const int rx = (r->flags & FILED_FILE_VMO_EXEC) != 0;
    int hit = filed_snapshot_cache_get_variant(&rt->snapshots,
                                               &stat,
                                               (uint64_t)r->offset,
                                               mapped,
                                               client_rights,
                                               rx,
                                               fd,
                                               &vmo_offset,
                                               &cached_pager);
    if (hit < 0)
        return hit;
    ++rt->file_vmo_requests;
    if (!hit) {
        ++rt->file_vmo_misses;
        rt->file_vmo_miss_bytes += length;
    }
#if defined(FILED_PERF_DIAG) && FILED_PERF_DIAG
    if ((rt->file_vmo_requests & 31) == 0)
        fprintf(
            stderr,
            "[filed] FILE_VMO_STATS requests=%llu misses=%llu miss_bytes=%llu cache_bytes=%llu\n",
            (unsigned long long)rt->file_vmo_requests,
            (unsigned long long)rt->file_vmo_misses,
            (unsigned long long)rt->file_vmo_miss_bytes,
            (unsigned long long)filed_snapshot_cache_resident_bytes(&rt->snapshots));
#endif
    if (hit) {
        response->result = (int64_t)length;
        response->handle = vmo_offset;
        response->service = cached_pager ? FILED_FILE_VMO_PAGER : 0;
        return 0;
    }
    filed_storage_stat_t cache_stat = stat;
    if (stat.snapshot_valid) {
        /* Do this only on a miss: an admitted cache entry already has a
         * classified immutable backing. Unknown backing is not cacheable;
         * the original stat still authorizes/coheres the caller's pager. */
        int memory = filed_storage_memory_backed(rt, r->handle);
        cache_stat.memory_backed = memory != 0;
    }
    /* Executable snapshots need the manifest's instruction/data boundaries
     * even for small DSOs. The eager raw-copy path makes LPR scan ELF data
     * as instructions; the size threshold is only a non-executable heuristic. */
    if (reusable && (rx || mapped > 64 * 1024)) {
        struct filed_pager_record *record = NULL;
        status = filed_pager_create(
            rt, r->handle, (uint64_t)r->offset, mapped, length, rx, &stat, rights, fd, &record);
        if (status)
            return status;
        filed_snapshot_cache_put_pager(
            &rt->snapshots, &cache_stat, (uint64_t)r->offset, mapped, *fd, record, rx);
        response->result = (int64_t)length;
        response->handle = 0;
        response->service = FILED_FILE_VMO_PAGER;
        return 0;
    }
#ifdef FILED_INTERNAL_MICROBENCH
    FILED_BENCH_STAGE(filed_bench_snapshot_cycles, 0, bench_stage);
#endif
    pacha_fd_t vmo = pacha_vmo_create(mapped, rights, 0);
    if (vmo < 16)
        return vmo < 0 ? vmo : -EIO;
#ifdef FILED_INTERNAL_MICROBENCH
    FILED_BENCH_STAGE(filed_bench_snapshot_cycles, 1, bench_stage);
#endif
    uint8_t *memory =
        pacha_mmap(vmo, mapped, PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
    if (!memory) {
        (void)pacha_fd_close(vmo);
        return -ENOMEM;
    }
#ifdef FILED_INTERNAL_MICROBENCH
    FILED_BENCH_STAGE(filed_bench_snapshot_cycles, 2, bench_stage);
#endif
    /* VMO_CREATE eagerly supplies zeroed pages. Preserve its untouched EOF
     * tail instead of writing the whole image a second time before PREAD. */
#ifdef FILED_INTERNAL_MICROBENCH
    FILED_BENCH_STAGE(filed_bench_snapshot_cycles, 3, bench_stage);
#endif
    int consistent = stat.snapshot_valid;
    size_t done = 0;
    while (!status && done < length) {
        size_t got = 0;
        status = filed_storage_snapshot_pread(rt,
                                              r->handle,
                                              (uint64_t)r->offset + done,
                                              memory + done,
                                              (size_t)length - done,
                                              &got,
                                              &stat,
                                              &consistent);
        if (!status && !got)
            break;
        done += got;
    }
    if (status)
        fprintf(stderr,
                "[filed] FILE_VMO snapshot pread handle=%llu done=%zu status=%d\n",
                (unsigned long long)r->handle,
                done,
                status);
#ifdef FILED_INTERNAL_MICROBENCH
    FILED_BENCH_STAGE(filed_bench_snapshot_cycles, 4, bench_stage);
#endif
    int unmapped = pacha_munmap(memory, mapped);
    if (unmapped) {
        /* An unretired writable fill mapping cannot be silently forgotten.
         * Stop this owner generation so process teardown releases it; never
         * publish/cache the VMO or keep accumulating such mappings. */
        rt->storage_generation = 0;
        if (!status)
            status = -EIO;
    }
#ifdef FILED_INTERNAL_MICROBENCH
    FILED_BENCH_STAGE(filed_bench_snapshot_cycles, 5, bench_stage);
#endif
    if (status) {
        (void)pacha_fd_close(vmo);
        return status;
    }
    if (consistent && done == length)
        filed_snapshot_cache_put_variant(
            &rt->snapshots, &cache_stat, (uint64_t)r->offset, mapped, vmo, rx);
    response->result = (int64_t)done;
    response->handle = 0;
    *fd = vmo;
    return 0;
}

static void wr64(uint8_t *p, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i)
        p[i] = (uint8_t)(value >> (8 * i));
}

static void wr32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(value >> (8 * i));
}

/* The checked device inode grants one PCM session, rather than ambient
 * audio authority in every Linux process. No launch ABI slot is needed. */
static int open_audio_session(pacha_fd_t endpoint, uint64_t flags, pacha_fd_t *out)
{
    const uint64_t rights = AUDIOD_CLIENT_RIGHTS;
    struct pacha_ipc_channel_pair pair = {.a = -1, .b = -1};
    int status = pacha_ipc_channel_create(&pair, rights, 0);
    if (status)
        return -EIO;
    struct pacha_ipc_fd fd = {.fd = (uint64_t)pair.b,
                              .rights = AUDIOD_SERVER_RIGHTS,
                              .transfer_flags = PACHA_IPC_TRANSFER_MOVE};
    const struct pacha_ipc_msg request = {.word0 = AUDIOD_MAGIC,
                                          .word1 = AUDIO_OPEN,
                                          .word2 = flags & (1u | 04000u | 02000000u),
                                          .word3 = 1,
                                          .fds = &fd,
                                          .fd_count = 1};
    struct pacha_ipc_msg reply = {0};
    int published = 0;
    status = pacha_ipc_call(endpoint, &request, &reply, PACHA_FD_WAIT_FOREVER, &published);
    if (published)
        pair.b = -1;
    if (status || reply.word0 != AUDIOD_MAGIC || reply.word3 != 1)
        status = -EIO;
    else
        status = (int)(int64_t)reply.word1;
    if (pair.b >= 16)
        (void)pacha_fd_close(pair.b);
    if (status)
        (void)pacha_fd_close(pair.a);
    else
        *out = pair.a;
    return status;
}

static int route_device(filed_runtime_t *rt,
                        const kb2_fs_request_t *request,
                        const uint8_t *bytes,
                        size_t size,
                        kb2_fs_response_t *response,
                        uint8_t *statx,
                        pacha_fd_t *device_fd)
{
    kb2_fs_request_t probe = *request;
    probe.opcode = KB2_FILESYSTEM_OP_DEVICE_ROUTE;
    uint64_t handle = 0;
    filed_storage_stat_t stat;
    int status = filed_storage_device_route(rt,
                                            &probe,
                                            bytes + KB2_FILESYSTEM_REQUEST_SIZE,
                                            size - KB2_FILESYSTEM_REQUEST_SIZE,
                                            &stat,
                                            &handle,
                                            statx);
    if (status)
        return status;
    uint32_t service = 0;
    if (!status && (stat.mode & 0170000) == 0020000) {
        if (stat.rdev_major == 14 && stat.rdev_minor == 3 && rt->audiod_pcm_endpoint_fd >= 16)
            service = FILED_SERVICE_AUDIOD_PCM;
        else if (stat.rdev_major == 226 && rt->gpud_drm_endpoint_fd >= 16)
            service = FILED_SERVICE_GPUD_DRM;
        else if (stat.rdev_major == 13 && rt->inputd_input_endpoint_fd >= 16)
            service = FILED_SERVICE_INPUTD_INPUT;
        else if ((stat.rdev_major == 4 || stat.rdev_major == 5) && rt->termd_tty_endpoint_fd >= 16)
            service = FILED_SERVICE_TERMD_TTY;
    }
    if (service == FILED_SERVICE_AUDIOD_PCM && device_fd) {
        if ((request->flags & 3u) != 1u)
            status = -EACCES;
        else
            status = open_audio_session(rt->audiod_pcm_endpoint_fd, request->flags, device_fd);
    }
    if (status || !service) {
        int closed = filed_storage_close(rt, handle);
        if (closed)
            return closed;
        return status ? status : -ENODEV;
    }
    response->result = 0;
    response->handle = handle;
    response->service = service;
    response->data_length = statx ? KB2_FILESYSTEM_STATX_SIZE : 0;
    return 0;
}

static int exec_request(filed_runtime_t *rt,
                        const kb2_fs_request_t *r,
                        const uint8_t *bytes,
                        const pacha_fd_t *sources,
                        size_t source_count,
                        pacha_fd_t *fds,
                        size_t *fd_count,
                        uint64_t *pkru_gate_word)
{
    if (!r->path.length || r->data.length < KB2_FILESYSTEM_EXEC_PAYLOAD_SIZE)
        return -EINVAL;
    filed_exec_path_t request;
    int status = filed_exec_payload_decode(bytes + r->data.offset,
                                           (size_t)r->data.length,
                                           (const char *)bytes + r->path.offset,
                                           r->handle,
                                           r->flags,
                                           &request);
    if (status)
        return status;
    uint64_t known = (1ull << 12) - 1;
    size_t expected =
        (size_t)request.inherit_fd_count + !!(request.flags & FILED_EXEC_BOOTSTRAP_FD);
    if (request.flags & ~known || expected != source_count ||
        request.inherit_fd_count > PACHA_PROCESS_CREATE_MAX_GRANTS - 7 ||
        (request.inherit_fd_count && !(request.flags & FILED_EXEC_INHERIT_FDS)) ||
        (request.fd_patch_count && !(request.flags & FILED_EXEC_PATCH_BOOTSTRAP_FDS)) ||
        (request.inherit_handle_count && !(request.flags & FILED_EXEC_INHERIT_HANDLES))) {
        status = -EINVAL;
        goto done;
    }
    pacha_fd_t bootstrap =
        request.flags & FILED_EXEC_BOOTSTRAP_FD ? sources[request.inherit_fd_count] : -1;
    /* Inherited handles are references in this authenticated Linux client.
     * Duplicates share struct file offsets; there is no userspace f_pos. */
    uint64_t *handles = request.inherit_handle_count
                            ? calloc((size_t)request.inherit_handle_count, sizeof(*handles))
                            : NULL;
    if (request.inherit_handle_count && !handles) {
        status = -ENOMEM;
        goto done;
    }
    for (uint64_t i = 0; i < request.inherit_handle_count; ++i) {
        kb2_fs_request_t dup = {.opcode = KB2_FILESYSTEM_OP_DUP,
                                .handle = request.inherit_handles[i]};
        kb2_fs_response_t response;
        status = filed_storage_request(rt, &dup, NULL, 0, &response, NULL, 0);
        if (status)
            break;
        handles[i] = response.handle;
    }
    if (!status && request.fd_patch_count) {
        struct pacha_fd_info info;
        if (bootstrap < 16 || pacha_fd_get_info(bootstrap, &info) ||
            info.kind != PACHA_FD_KIND_VMO || info.size < 8 || info.size > SIZE_MAX)
            status = -EINVAL;
        void *mapping = !status ? pacha_mmap(bootstrap,
                                             info.size,
                                             PACHA_PROT_READ | PACHA_PROT_WRITE,
                                             PACHA_MMAP_SHARED,
                                             0)
                                : NULL;
        if (!status && !mapping)
            status = -ENOMEM;
        for (uint64_t i = 0; !status && i < request.fd_patch_count; ++i) {
            const filed_exec_fd_patch_t *p = &request.fd_patches[i];
            uint64_t value = 0;
            if (p->offset > info.size - 8) {
                status = -EINVAL;
                break;
            }
            if (p->kind == FILED_EXEC_PATCH_INHERIT_FD && p->index < request.inherit_fd_count)
                value = request.fd_grants[p->index].target;
            else if (p->kind == FILED_EXEC_PATCH_BOOTSTRAP_FD && !p->index)
                value = request.flags & FILED_EXEC_LINUX_LPR ? FILED_EXEC_LPR_BOOTSTRAP_FD
                                                             : FILED_EXEC_NATIVE_BOOTSTRAP_FD;
            else if (p->kind == FILED_EXEC_PATCH_INHERIT_HANDLE &&
                     p->index < request.inherit_handle_count)
                value = handles[p->index];
            else {
                status = -EINVAL;
                break;
            }
            wr64((uint8_t *)mapping + p->offset, value);
        }
        if (mapping)
            (void)pacha_munmap(mapping, info.size);
    }
    uint64_t handle = 0;
#if defined(FILED_EXEC_STAGE_REPORT) && FILED_EXEC_STAGE_REPORT
    uint64_t permission_start = pacha_trace_read_tsc();
#endif
    if (!status)
        status =
            filed_storage_exec_open(rt, r->handle, (const char *)bytes + r->path.offset, &handle);
#if defined(FILED_EXEC_STAGE_REPORT) && FILED_EXEC_STAGE_REPORT
    filed_exec_linux_lpr_profile_open(pacha_trace_read_tsc() - permission_start);
#endif
    pacha_fd_t process = -1, thread = -1;
    if (!status && r->opcode == KB2_FILESYSTEM_OP_EXEC_SELF) {
        if (!(request.flags & FILED_EXEC_LINUX_LPR) || source_count != 1 ||
            !(request.flags & FILED_EXEC_BOOTSTRAP_FD) || request.inherit_fd_count ||
            request.inherit_handle_count || request.fd_patch_count)
            status = -EINVAL;
        else
            status = filed_exec_linux_lpr_prepare_self(
                rt, handle, &request, &process, &thread, pkru_gate_word);
    } else if (!status)
        status = filed_exec_handle(
            rt, handle, &request, sources, request.inherit_fd_count, bootstrap, &process, &thread);
    if (handle)
        (void)filed_storage_exec_close(rt, handle);
    pacha_fd_t bootstrap_copy = -1;
    int bootstrap_copy_failed = 0;
    if (!status && r->opcode == KB2_FILESYSTEM_OP_EXEC_SELF) {
        /* DUP attenuates explicitly: zero is not inherited authority. The
         * source also needs TRANSFER for IPC_REPLY; the recipient retains
         * SET_FLAGS for CLOEXEC but does not receive TRANSFER. */
        uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_MAP_READ |
                          PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_SET_FLAGS | PACHA_FD_RIGHT_TRANSFER;
        long copy = pacha_fd_fcntl(bootstrap, PACHA_FD_FCNTL_DUP, 16, rights);
        /* Native rejection codes are positive, not successful Linux results. */
        if (copy < 16) {
            status = copy < 0 ? (int)copy : -EIO;
            bootstrap_copy_failed = 1;
        } else
            bootstrap_copy = (int)copy;
    }
    if (!status) {
        fds[0] = process;
        fds[1] = thread;
        *fd_count = 2;
        if (bootstrap_copy >= 16) {
            fds[2] = bootstrap_copy;
            *fd_count = 3;
        }
    } else {
        int cleanup_status = 0;
        if (process >= 16) {
            long killed = pacha_syscall2(PACHA_PROCESS_SYSCALL_KILL, (uint64_t)process, 1);
            if (killed)
                cleanup_status = killed < 0 ? (int)killed : -EIO;
            int closed = pacha_fd_close(process);
            if (closed && !cleanup_status)
                cleanup_status = closed < 0 ? closed : -EIO;
        }
        if (thread >= 16) {
            int closed = pacha_fd_close(thread);
            if (closed && !cleanup_status)
                cleanup_status = closed < 0 ? closed : -EIO;
        }
        /* Never claim the failed-copy unwind succeeded if a native cleanup
         * operation rejected it; still attempt every owned descriptor. */
        if (bootstrap_copy_failed && cleanup_status)
            status = cleanup_status;
    }
    if (status)
        for (uint64_t i = 0; i < request.inherit_handle_count; ++i)
            if (handles[i])
                (void)filed_storage_close(rt, handles[i]);
    free(handles);
done:
    filed_exec_payload_destroy(&request);
    return status;
}

static int reserve_session(filed_runtime_t *rt, uint64_t minimum, struct filed_session **out)
{
    if (!rt->actor)
        return -EPERM;
    struct filed_session *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->vmo_fd = s->doorbell_fd = -1;
    s->client = rt->actor;
    filed_mutex_lock(&rt->storage_exchange_lock);
    int status = filed_storage_owner_client_config(rt->storage, rt->actor->id, minimum, &s->config);
    filed_mutex_unlock(&rt->storage_exchange_lock);
    if (status) {
        free(s);
        /* Pre-publication resource pressure is not a sandbox generation fault.
         * Existing clients continue and a released lease restores admission. */
        if (status != -EINVAL && status != -EOVERFLOW && status != -ENOMEM && status != -EAGAIN)
            rt->storage_generation = 0;
        return status;
    }
    s->next = rt->sessions;
    rt->sessions = s;
    *out = s;
    return 0;
}

static int attach_session(filed_runtime_t *rt,
                          const kb2_fs_request_t *r,
                          const pacha_fd_t *sources,
                          size_t count)
{
    if (!rt->actor)
        return -EPERM;
    if (count != 2 || !r->second_handle || sources[0] == sources[1])
        return -EINVAL;
    struct filed_session *s = rt->sessions;
    while (s &&
           (s->client != rt->actor || s->detaching || s->config.channel_id != r->second_handle))
        s = s->next;
    if (!s)
        return -ENOENT;
    if (s->attached)
        return -EEXIST;
    if (r->generation != s->config.generation)
        return -ESTALE;
    if (r->mask != s->config.queue_size || r->length != s->config.arena_bytes)
        return -EINVAL;
    size_t size, offset;
    int status = ph_fs_channel_layout(&s->config, &size, &offset);
    if (status)
        return status;
    struct pacha_fd_info info;
    if (pacha_fd_get_info(sources[0], &info) || info.kind != PACHA_FD_KIND_VMO ||
        info.size != size ||
        (info.rights & (PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_MAP_READ |
                        PACHA_FD_RIGHT_MAP_WRITE)) !=
            (PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_MAP_READ |
             PACHA_FD_RIGHT_MAP_WRITE))
        return -EINVAL;
    if (pacha_fd_get_info(sources[1], &info) || info.kind != PACHA_FD_KIND_CHANNEL ||
        (info.rights & (PH_FS_CLIENT_DOORBELL_RIGHTS | PACHA_FD_RIGHT_TRANSFER)) !=
            (PH_FS_CLIENT_DOORBELL_RIGHTS | PACHA_FD_RIGHT_TRANSFER))
        return -EACCES;
    /* Record ambiguous transferred inventory before publication. There is no
     * filed-side mapping, descriptor consumption or payload rewriting. */
    s->attached = 1;
    s->vmo_fd = sources[0];
    s->doorbell_fd = sources[1];
    filed_mutex_lock(&rt->storage_exchange_lock);
    status = filed_storage_owner_client_bind(rt->storage, &s->config, sources[0], sources[1]);
    filed_mutex_unlock(&rt->storage_exchange_lock);
    if (status)
        rt->storage_generation = 0;
    return status;
}

/* Drops filed's copies of the queue backing once storage sent RELEASED. */
static int release_session(filed_runtime_t *rt, struct filed_session *s)
{
    int status = 0;
    if (s->vmo_fd >= 16) {
        status = pacha_fd_close(s->vmo_fd);
        if (!status)
            s->vmo_fd = -1;
    }
    if (!status && s->doorbell_fd >= 16) {
        status = pacha_fd_close(s->doorbell_fd);
        if (!status)
            s->doorbell_fd = -1;
    }
    if (status)
        rt->storage_generation = 0;
    return status;
}

static int
detach_session(filed_runtime_t *rt, const kb2_fs_request_t *r, size_t size, size_t source_count)
{
    if (size != KB2_FILESYSTEM_REQUEST_SIZE || source_count || r->handle || r->offset ||
        r->length || r->flags || r->mode || r->resolve || r->mask || r->uid || r->gid || r->umask ||
        r->capabilities || r->path.offset || r->path.length || r->second_path.offset ||
        r->second_path.length || r->groups.offset || r->groups.length || r->data.offset ||
        r->data.length)
        return -EINVAL;
    if (!rt->actor)
        return -EPERM;
    struct filed_session *s = rt->sessions;
    while (s &&
           (s->client != rt->actor || s->detaching || s->config.channel_id != r->second_handle))
        s = s->next;
    if (!s)
        return -ENOENT;
    if (r->generation != s->config.generation)
        return -ESTALE;
    /* Storage answers RELEASED only after the queue's accepted jobs finish.
     * The caller only drops its own mapping and descriptors after this
     * reply, so answer now; the reaper closes our backing after the ACK. */
    filed_mutex_lock(&rt->storage_exchange_lock);
    int status = filed_storage_owner_client_release_begin(rt->storage, s->config.channel_id);
    filed_mutex_unlock(&rt->storage_exchange_lock);
    if (status) {
        rt->storage_generation = 0;
        return status;
    }
    s->detaching = 1;
    ++rt->detaching_sessions;
    return 0;
}

static int dispatch_wire(filed_runtime_t *rt,
                         const kb2_fs_request_t *r,
                         const uint8_t *bytes,
                         size_t size,
                         uint8_t *out,
                         size_t capacity,
                         size_t *used,
                         const pacha_fd_t *sources,
                         size_t source_count,
                         pacha_fd_t *fds,
                         size_t *fd_count)
{
    kb2_fs_response_t response = {
        .opcode = r->opcode, .generation = r->generation, .sequence = r->sequence};
    int status = authorize(rt, r);
    *fd_count = 0;
    if (!status)
        switch (r->opcode) {
        case KB2_FILESYSTEM_OP_HELLO:
            if (r->flags == 1) {
                if (capacity < KB2_FILESYSTEM_RESPONSE_SIZE + KB2_FILESYSTEM_QUEUE_CONFIG_SIZE)
                    status = -ENOSPC;
                else {
                    struct filed_session *s = NULL;
                    status = reserve_session(rt, r->length, &s);
                    if (status)
                        break;
                    uint8_t *config = out + KB2_FILESYSTEM_RESPONSE_SIZE;
                    memset(config, 0, KB2_FILESYSTEM_QUEUE_CONFIG_SIZE);
                    wr64(config + KB2_FILESYSTEM_QUEUE_CONFIG_GENERATION_OFFSET,
                         s->config.generation);
                    wr64(config + KB2_FILESYSTEM_QUEUE_CONFIG_CHANNEL_ID_OFFSET,
                         s->config.channel_id);
                    wr64(config + KB2_FILESYSTEM_QUEUE_CONFIG_ARENA_BYTES_OFFSET,
                         s->config.arena_bytes);
                    wr32(config + KB2_FILESYSTEM_QUEUE_CONFIG_QUEUE_SIZE_OFFSET,
                         s->config.queue_size);
                    response.data_length = KB2_FILESYSTEM_QUEUE_CONFIG_SIZE;
                    response.handle = s->config.channel_id;
                }
            } else if (r->flags)
                status = -EINVAL;
            break;
        case KB2_FILESYSTEM_OP_CLIENT_REGISTER:
            status = filed_client_create(rt, r, bytes, size, &fds[0], &response.handle);
            if (!status)
                *fd_count = 1;
            break;
        case KB2_FILESYSTEM_OP_CLIENT_CREDENTIALS:
            status = filed_client_credentials(rt, r, bytes, size);
            break;
        case KB2_FILESYSTEM_OP_CLIENT_UNREGISTER: {
            struct filed_client *client = rt->clients;
            while (client && client->id != r->client)
                client = client->next;
            if (!client || client->retiring)
                status = -ESRCH;
            else
                status = filed_client_release(rt, client);
            break;
        }
        case KB2_FILESYSTEM_OP_SERVICE_BIND: {
            if (r->mode == FILED_SERVICE_BACKLIGHT) {
                if (rt->actor || source_count != 1)
                    status = -EPERM;
                else
                    status = filed_storage_owner_bind_backlight(rt->storage, sources[0]);
                /* SERVICE_BIND takes ownership on success. Storage has its own reference. */
                if (!status)
                    (void)pacha_fd_close(sources[0]);
                break;
            }
            pacha_fd_t *target = NULL;
            switch (r->mode) {
            case FILED_SERVICE_NETD_SOCKET:
                target = &rt->netd_socket_endpoint_fd;
                break;
            case FILED_SERVICE_TERMD_TTY:
                target = &rt->termd_tty_endpoint_fd;
                break;
            case FILED_SERVICE_GPUD_DRM:
                target = &rt->gpud_drm_endpoint_fd;
                break;
            case FILED_SERVICE_INPUTD_INPUT:
                target = &rt->inputd_input_endpoint_fd;
                break;
            case FILED_SERVICE_AUDIOD_PCM:
                target = &rt->audiod_pcm_endpoint_fd;
                break;
            default:
                status = -EINVAL;
                break;
            }
            if (!status && source_count != 1)
                status = -EINVAL;
            if (!status) {
                if (*target >= 16)
                    (void)pacha_fd_close(*target);
                *target = sources[0];
            }
            break;
        }
        case KB2_FILESYSTEM_OP_SESSION_ATTACH:
            status = attach_session(rt, r, sources, source_count);
            if (!status)
                response.handle = r->second_handle;
            break;
        case KB2_FILESYSTEM_OP_SESSION_DETACH:
            status = detach_session(rt, r, size, source_count);
            if (!status)
                response.handle = r->second_handle;
            break;
        case KB2_FILESYSTEM_OP_EXEC_PATH:
        case KB2_FILESYSTEM_OP_EXEC_SELF: {
            uint64_t pkru_gate_word = 0;
            status =
                exec_request(rt, r, bytes, sources, source_count, fds, fd_count, &pkru_gate_word);
            if (!status && r->opcode == KB2_FILESYSTEM_OP_EXEC_SELF)
                response.handle = pkru_gate_word;
            break;
        }
        case KB2_FILESYSTEM_OP_FILE_VMO:
            if (source_count)
                status = -EINVAL;
            else {
                status = make_file_vmo(rt, r, &response, &fds[0]);
                if (status)
                    fprintf(stderr,
                            "[filed] FILE_VMO failed status=%d handle=%llu length=%llu\n",
                            status,
                            (unsigned long long)r->handle,
                            (unsigned long long)r->length);
            }
            if (!status)
                *fd_count = 1;
            break;
        case KB2_FILESYSTEM_OP_SHARED_FILE_VMO:
            if (source_count || r->offset < 0 || !r->length ||
                (r->length | (uint64_t)r->offset) & 4095 || r->flags & ~UINT64_C(3)) {
                status = -EINVAL;
            } else {
                kb2_fs_request_t control = {.opcode = KB2_FILESYSTEM_OP_SHARED_FILE_VMO,
                                            .client = rt->actor ? rt->actor->id : 1,
                                            .credential_generation =
                                                rt->actor ? rt->actor->credential_generation : 1,
                                            .handle = r->handle,
                                            .offset = r->offset,
                                            .length = r->length,
                                            .flags = r->flags,
                                            .mask = r->mask};
                kb2_fs_response_t exported;
                status =
                    filed_owner_control(rt, &control, NULL, KB2_FILESYSTEM_REQUEST_SIZE, &exported);
                if (!status) {
                    filed_mutex_lock(&rt->storage_exchange_lock);
                    status = filed_storage_owner_take_shared(
                        rt->storage, exported.handle, control.sequence, r->length, &fds[0]);
                    filed_mutex_unlock(&rt->storage_exchange_lock);
                }
                if (!status) {
                    *fd_count = 1;
                    response.result = exported.result;
                } else {
                    filed_mutex_lock(&rt->storage_exchange_lock);
                    (void)filed_storage_owner_cancel_shared(rt->storage);
                    filed_mutex_unlock(&rt->storage_exchange_lock);
                }
            }
            break;
        case KB2_FILESYSTEM_OP_TRANSFER_DUP: {
            if (source_count != 1) {
                status = -EINVAL;
                break;
            }
            struct filed_lease *lease = calloc(1, sizeof(*lease));
            if (!lease) {
                status = -ENOMEM;
                break;
            }
            kb2_fs_request_t control = {.opcode = KB2_FILESYSTEM_OP_TRANSFER_DUP,
                                        .client = rt->actor ? rt->actor->id : 1,
                                        .second_handle = 1,
                                        .handle = r->handle,
                                        .credential_generation =
                                            rt->actor ? rt->actor->credential_generation : 1};
            kb2_fs_response_t transferred;
            status =
                filed_owner_control(rt, &control, NULL, KB2_FILESYSTEM_REQUEST_SIZE, &transferred);
            if (status) {
                free(lease);
                break;
            }
            *lease = (struct filed_lease){.next = rt->leases,
                                          .id = transferred.handle,
                                          .handle = transferred.handle,
                                          .client = 1,
                                          .fd = sources[0]};
            rt->leases = lease;
            response.handle = lease->id;
            break;
        }
        case KB2_FILESYSTEM_OP_DEVICE_ROUTE:
            if (source_count)
                status = -EINVAL;
            else if (capacity < KB2_FILESYSTEM_RESPONSE_SIZE + KB2_FILESYSTEM_STATX_SIZE)
                status = -ENOSPC;
            else {
                fds[0] = -1;
                status = route_device(
                    rt, r, bytes, size, &response, out + KB2_FILESYSTEM_RESPONSE_SIZE, &fds[0]);
                if (!status && fds[0] >= 16)
                    *fd_count = 1;
            }
            break;
        case KB2_FILESYSTEM_OP_OPENAT2:
            if (rt->actor) {
                status = -EPERM;
                break;
            }
            if (source_count) {
                status = -EINVAL;
                break;
            }
            status = relay(rt, r, bytes, size, out, capacity, used);
            if (status)
                return status;
            if (kb2_fs_response_decode(out, *used, &response))
                return -EPROTO;
            if (response.result == -ENXIO || response.result == -ENODEV) {
                int routed = route_device(rt, r, bytes, size, &response, NULL, NULL);
                if (!routed) {
                    if (kb2_fs_response_encode(out, capacity, &response))
                        return -EPROTO;
                    *used = KB2_FILESYSTEM_RESPONSE_SIZE;
                }
            }
            return 0;
        default:
            if (source_count)
                status = -EINVAL;
            else if (rt->actor)
                status = -EPERM;
            else
                return relay(rt, r, bytes, size, out, capacity, used);
        }
    if (status)
        response.result = status;
    if (status) {
        response.handle = 0;
        response.service = 0;
        response.data_length = 0;
    }
    if (kb2_fs_response_encode(out, capacity, &response))
        return -EPROTO;
    *used = KB2_FILESYSTEM_RESPONSE_SIZE + (size_t)response.data_length;
    return 0;
}

static int retained_source(uint32_t opcode, int64_t status)
{
    return !status &&
           (opcode == KB2_FILESYSTEM_OP_SERVICE_BIND ||
            opcode == KB2_FILESYSTEM_OP_SESSION_ATTACH || opcode == KB2_FILESYSTEM_OP_TRANSFER_DUP);
}

int filed_receive(filed_runtime_t *rt, pacha_fd_t endpoint)
{
    struct pacha_ipc_fd incoming[PACHA_IPC_MAX_TRANSFER_FDS] = {{0}};
    struct pacha_ipc_msg message = {.fds = incoming, .fd_capacity = PACHA_IPC_MAX_TRANSFER_FDS};
    int status = pacha_ipc_recv(endpoint, &message);
    if (status)
        return status;
    pacha_fd_t reply = PACHA_IPC_REPLY_IMPLICIT;
    struct pacha_fd_info info;
    void *mapping = NULL;
    uint8_t *snapshot = NULL, *output = NULL;
    size_t mapped = 0, used = 0;
    uint8_t inline_request[KB2_FILESYSTEM_REQUEST_SIZE];
    uint8_t inline_output[KB2_FILESYSTEM_RESPONSE_SIZE];
    const int inline_control = !!(message.word0 & FILED_CONTROL_INLINE);
    pacha_fd_t fds[3] = {-1, -1, -1};
    size_t fd_count = 0;
    kb2_fs_request_t request = {0};
    status = -EINVAL;
    if (inline_control) {
        if (!filed_control_request_decode(&message, &request) &&
            !kb2_fs_request_encode(
                inline_request, sizeof(inline_request), sizeof(inline_request), &request)) {
            pacha_fd_t sources[PACHA_IPC_MAX_TRANSFER_FDS];
            for (size_t i = 0; i < message.fd_count; i++)
                sources[i] = (pacha_fd_t)incoming[i].fd;
            output = inline_output;
            status = dispatch_wire(rt,
                                   &request,
                                   inline_request,
                                   sizeof(inline_request),
                                   output,
                                   sizeof(inline_output),
                                   &used,
                                   sources,
                                   message.fd_count,
                                   fds,
                                   &fd_count);
        }
    } else if (message.fd_count >= 1 && message.word1 >= KB2_FILESYSTEM_REQUEST_SIZE &&
               message.word2 >= KB2_FILESYSTEM_RESPONSE_SIZE && message.word1 <= SIZE_MAX &&
               message.word2 <= SIZE_MAX && !pacha_fd_get_info((pacha_fd_t)incoming[0].fd, &info) &&
               info.kind == PACHA_FD_KIND_VMO && info.size >= message.word1 &&
               info.size >= message.word2 && info.size <= SIZE_MAX) {
        mapped = (size_t)info.size;
        mapping = pacha_mmap((pacha_fd_t)incoming[0].fd,
                             mapped,
                             PACHA_PROT_READ | PACHA_PROT_WRITE,
                             PACHA_MMAP_SHARED,
                             0);
        snapshot = malloc((size_t)message.word1);
        output = malloc((size_t)message.word2);
        if (mapping && snapshot && output) {
            memcpy(snapshot, mapping, (size_t)message.word1);
            if (!kb2_fs_request_decode(snapshot, (size_t)message.word1, message.word1, &request) &&
                request.opcode == message.word0 && request.sequence == message.word3 &&
                !kb2_fs_request_validate_paths(snapshot, (size_t)message.word1, &request)) {
                pacha_fd_t sources[PACHA_IPC_MAX_TRANSFER_FDS];
                size_t source_count = (size_t)message.fd_count - 1;
                for (size_t i = 0; i < source_count; ++i)
                    sources[i] = (pacha_fd_t)incoming[i + 1].fd;
                status = dispatch_wire(rt,
                                       &request,
                                       snapshot,
                                       (size_t)message.word1,
                                       output,
                                       (size_t)message.word2,
                                       &used,
                                       sources,
                                       source_count,
                                       fds,
                                       &fd_count);
                if (!status)
                    memcpy(mapping, output, used);
            }
        } else
            status = -ENOMEM;
    }
    int64_t result = status;
    if (!status) {
        kb2_fs_response_t response;
        if (kb2_fs_response_decode(output, used, &response))
            result = -EPROTO;
        else
            result = response.result;
    }
    {
        struct pacha_ipc_fd outbound[3] = {{0}};
        int prepare_status = 0;
        for (size_t i = 0; i < fd_count; ++i) {
            uint64_t rights = 0;
            if (request.opcode == KB2_FILESYSTEM_OP_CLIENT_REGISTER)
                rights = FILED_CLIENT_REGISTER_RIGHTS;
            else if (request.opcode == KB2_FILESYSTEM_OP_DEVICE_ROUTE)
                rights = AUDIOD_CLIENT_RIGHTS;
            else if (request.opcode == KB2_FILESYSTEM_OP_FILE_VMO) {
                rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER |
                         PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_MAP_READ;
                /* WRITE requests modify their private COW, never this VMO. */
                if (request.flags & FILED_FILE_VMO_EXEC)
                    rights |= PACHA_FD_RIGHT_MAP_EXEC;
            } else if (request.opcode == KB2_FILESYSTEM_OP_SHARED_FILE_VMO) {
                struct pacha_fd_info shared;
                const uint64_t base = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
                                      PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_DUP |
                                      PACHA_FD_RIGHT_MAP_READ;
                const uint64_t allowed = base | PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_MAP_EXEC;
                prepare_status = pacha_fd_get_info(fds[i], &shared);
                if (!prepare_status && (shared.kind != PACHA_FD_KIND_VMO ||
                                        (shared.rights & base) != base || shared.rights & ~allowed))
                    prepare_status = -EPROTO;
                if (prepare_status)
                    break;
                // Linux may attenuate requested WRITE/EXEC (seals/noexec).
                // Forward that actual capability, never process rights or
                // rights reconstructed from the unattenuated request flags.
                rights = shared.rights;
            } else if (request.opcode == KB2_FILESYSTEM_OP_EXEC_SELF) {
                rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_WAIT |
                         PACHA_FD_RIGHT_SET_CONTEXT;
                if (!i)
                    rights |= PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_KILL |
                              PACHA_FD_RIGHT_MAP_INTO;
                else if (i == 1)
                    rights |= PACHA_FD_RIGHT_KILL;
                else
                    rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
                             PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_DUP |
                             PACHA_FD_RIGHT_SET_FLAGS;
            } else {
                rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_WAIT |
                         PACHA_FD_RIGHT_KILL;
                if (!i) {
                    rights |= PACHA_FD_RIGHT_POLL;
                    if (request.flags & FILED_EXEC_TRANSFER_PROCESS_FD)
                        rights |= PACHA_FD_RIGHT_TRANSFER;
                } else if (request.flags & FILED_EXEC_DEFER_START)
                    rights |= PACHA_FD_RIGHT_START;
            }
            outbound[i] = (struct pacha_ipc_fd){.fd = (uint64_t)fds[i],
                                                .rights = rights,
                                                .transfer_flags = PACHA_IPC_TRANSFER_MOVE |
                                                                  PACHA_IPC_TRANSFER_CLOEXEC};
        }
        struct pacha_ipc_msg response = {
            .word0 = message.word0,
            .word1 = (uint64_t)(int64_t)(prepare_status ? prepare_status : result),
            .word2 = status || prepare_status ? 0 : used,
            .word3 = message.word3,
            .fds = outbound,
            .fd_count = prepare_status ? 0 : fd_count};
        if (inline_control) {
            kb2_fs_response_t decoded = {0};
            if (!status)
                (void)kb2_fs_response_decode(output, used, &decoded);
            response.word0 = FILED_CONTROL_INLINE | (uint32_t)message.word0;
            response.word2 = prepare_status ? 0 : decoded.handle;
            response.word3 = prepare_status ? 0 : decoded.service;
        }
        int reply_status = pacha_ipc_reply(reply, &response);
        if (reply_status) {
            const struct pacha_ipc_msg failed = {0};
            (void)pacha_ipc_reply(PACHA_IPC_REPLY_IMPLICIT, &failed);
            for (size_t i = 0; i < fd_count; ++i)
                if (fds[i] >= 16)
                    (void)pacha_fd_close(fds[i]);
            status = reply_status;
        } else if (prepare_status) {
            for (size_t i = 0; i < fd_count; ++i)
                if (fds[i] >= 16)
                    (void)pacha_fd_close(fds[i]);
            status = prepare_status;
        }
    }
    if (mapping)
        (void)pacha_munmap(mapping, mapped);
    free(snapshot);
    if (!inline_control)
        free(output);
    int keep = retained_source(request.opcode, result) ||
               (request.opcode == KB2_FILESYSTEM_OP_SESSION_ATTACH && !rt->storage_generation);
    for (size_t i = 0; i < message.fd_count; ++i)
        if (!(keep && i >= (inline_control ? 0u : 1u)))
            (void)pacha_fd_close((pacha_fd_t)incoming[i].fd);
    return status;
}

int filed_sessions_release_begin(filed_runtime_t *rt, struct filed_client *client)
{
    for (struct filed_session *s = rt->sessions; s; s = s->next) {
        if (s->client != client || s->remote_released || s->detaching)
            continue;
        filed_mutex_lock(&rt->storage_exchange_lock);
        int status = filed_storage_owner_client_release_begin(rt->storage, s->config.channel_id);
        filed_mutex_unlock(&rt->storage_exchange_lock);
        if (status) {
            rt->storage_generation = 0;
            return status;
        }
    }
    return 0;
}

/* 1: the session was released and freed, 0: its ACK is pending. */
static int session_release_finish(filed_runtime_t *rt, struct filed_session **cursor)
{
    struct filed_session *s = *cursor;
    if (!s->remote_released) {
        filed_mutex_lock(&rt->storage_exchange_lock);
        int released = filed_storage_owner_client_release_poll(rt->storage, s->config.channel_id);
        filed_mutex_unlock(&rt->storage_exchange_lock);
        if (released < 0) {
            rt->storage_generation = 0;
            return released;
        }
        if (!released)
            return 0;
        s->remote_released = 1;
    }
    int status = release_session(rt, s);
    if (status)
        return status;
    *cursor = s->next;
    if (s->detaching)
        --rt->detaching_sessions;
    free(s);
    return 1;
}

int filed_sessions_release_finish(filed_runtime_t *rt, struct filed_client *client)
{
    int pending = 0;
    struct filed_session **cursor = &rt->sessions;
    while (*cursor) {
        if ((*cursor)->client != client) {
            cursor = &(*cursor)->next;
            continue;
        }
        int status = session_release_finish(rt, cursor);
        if (status < 0)
            return status;
        if (!status) {
            pending = 1;
            cursor = &(*cursor)->next;
        }
    }
    return !pending;
}

int filed_sessions_reap_detached(filed_runtime_t *rt)
{
    struct filed_session **cursor = &rt->sessions;
    while (*cursor && rt->detaching_sessions) {
        if (!(*cursor)->detaching) {
            cursor = &(*cursor)->next;
            continue;
        }
        int status = session_release_finish(rt, cursor);
        if (status < 0)
            return status;
        if (!status)
            cursor = &(*cursor)->next;
    }
    return 0;
}

static int lease_receive(filed_runtime_t *rt, struct filed_lease *lease)
{
    struct pacha_ipc_fd fds[PACHA_IPC_MAX_TRANSFER_FDS] = {{0}};
    struct pacha_ipc_msg request = {.fds = fds, .fd_capacity = PACHA_IPC_MAX_TRANSFER_FDS};
    int status = pacha_ipc_recv(lease->fd, &request);
    if (status)
        return status;
    pacha_fd_t reply = PACHA_IPC_REPLY_IMPLICIT;
    uint64_t handle = 0;
    status = -EINVAL;
    struct filed_client *client = rt->clients;
    while (client && client->id != request.word2)
        client = client->next;
    if (client && client->retiring)
        client = NULL;
    if (request.fd_count == 0 && client && request.word0 == FILED_LEASE_MAGIC &&
        request.word1 == lease->id) {
        if (lease->client == client->id) {
            handle = lease->handle;
            status = 0;
        } else if (lease->client != 1)
            status = -EPERM;
        else {
            kb2_fs_request_t control = {.opcode = KB2_FILESYSTEM_OP_TRANSFER_DUP,
                                        .client = 1,
                                        .second_handle = client->id,
                                        .handle = lease->handle,
                                        .credential_generation = 1};
            kb2_fs_response_t response;
            status =
                filed_owner_control(rt, &control, NULL, KB2_FILESYSTEM_REQUEST_SIZE, &response);
            if (!status) {
                handle = response.handle;
                rt->actor = NULL;
                int close = filed_storage_close(rt, lease->handle);
                if (close) {
                    /* Duplication already published a Linux reference. An
                     * ambiguous escrow close cannot leave this owner alive
                     * with two competing lease states. Still reply and drop
                     * received capabilities before retiring the generation. */
                    rt->storage_generation = 0;
                    status = close;
                    handle = 0;
                } else {
                    lease->handle = handle;
                    lease->client = client->id;
                }
            }
        }
    }
    {
        struct pacha_ipc_msg response = {.word0 = FILED_LEASE_MAGIC,
                                         .word1 = (uint64_t)(int64_t)status,
                                         .word2 = handle,
                                         .word3 = request.word3};
        (void)pacha_ipc_reply(reply, &response);
    }
    for (size_t i = 0; i < request.fd_count; ++i)
        (void)pacha_fd_close((pacha_fd_t)fds[i].fd);
    return 0;
}

static int retire_lease(filed_runtime_t *rt, struct filed_lease *lease)
{
    if (!rt->storage_generation)
        return -EIO;
    int status = 0;
    if (lease->client == 1 && lease->handle) {
        status = filed_storage_close(rt, lease->handle);
        if (!status)
            lease->handle = 0;
    }
    if (!status)
        status = pacha_fd_close(lease->fd);
    /* Escrow close and endpoint close are separate ownership transitions.
     * Failure retains the lease, including a still-owned FD, without repeating
     * an already acknowledged Linux close or discarding an uncertain one. */
    if (status)
        rt->storage_generation = 0;
    else
        lease->fd = -1;
    return status;
}

int filed_runtime_serve(filed_runtime_t *rt)
{
    if (!rt || rt->client_endpoint_fd < 16)
        return -EINVAL;
    static struct pacha_fd_wait_retained_item large_wait[PACHA_PERSISTENT_POLL_MAX_FDS];
    static struct pacha_fd_wait_retained retained_wait = {.large = &large_wait};
    for (;;) {
        if (rt->snapshots.limit || rt->snapshots.count) {
            filed_snapshot_cache_reserve_fds(&rt->snapshots);
        }
        /* Released clients wait here for storage's RELEASED, never inside a
         * request: every other client keeps being served meanwhile. */
        int reaped = filed_clients_reap(rt);
        if (reaped) {
            filed_snapshot_cache_clear(&rt->snapshots);
            return reaped;
        }
        pacha_fd_t storage_events = rt->releasing_clients || rt->detaching_sessions
                                        ? filed_storage_owner_event_fd(rt->storage)
                                        : -1;
        size_t count = 1;
        for (struct filed_client *c = rt->clients; c; c = c->next)
            count += !c->retiring;
        for (struct filed_lease *l = rt->leases; l; l = l->next)
            ++count;
        if (rt->unix_path_fd >= 16)
            ++count;
        if (storage_events >= 16)
            ++count;
        if (count > SIZE_MAX / sizeof(struct pacha_pollfd))
            return -EOVERFLOW;
        struct pacha_pollfd *poll = calloc(count, sizeof(*poll));
        if (!poll)
            return -ENOMEM;
        size_t at = 0;
        uint64_t events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP;
        poll[at++] = (struct pacha_pollfd){.fd = rt->client_endpoint_fd, .events = events};
        if (rt->unix_path_fd >= 16)
            poll[at++] = (struct pacha_pollfd){.fd = rt->unix_path_fd, .events = events};
        if (storage_events >= 16)
            poll[at++] =
                (struct pacha_pollfd){.fd = storage_events, .events = PACHA_FD_EVENT_READABLE};
        for (struct filed_client *c = rt->clients; c; c = c->next)
            if (!c->retiring)
                poll[at++] = (struct pacha_pollfd){.fd = c->fd, .events = events};
        for (struct filed_lease *l = rt->leases; l; l = l->next)
            poll[at++] = (struct pacha_pollfd){.fd = l->fd, .events = events};
        long waited =
            pacha_fd_wait_many_retained(&retained_wait, poll, count, PACHA_FD_WAIT_FOREVER);
        if (waited == PACHA_ERR_NOT_READY) {
            free(poll);
            continue;
        }
        if (waited < 0) {
            free(poll);
            return (int)waited;
        }
        int status = 0;
        /* Resolve each ready descriptor against the live lists again: an
         * earlier manager request may have removed a client and its sessions. */
        for (size_t i = 0; i < count; ++i) {
            if (!poll[i].revents)
                continue;
            rt->actor = NULL;
            if (poll[i].fd == (uint64_t)rt->client_endpoint_fd)
                status = filed_receive(rt, poll[i].fd);
            else if (poll[i].fd == (uint64_t)rt->unix_path_fd)
                status = filed_unix_path_receive(rt);
            else if (storage_events >= 16 && poll[i].fd == (uint64_t)storage_events)
                status = 0;
            else {
                struct filed_client *client = rt->clients;
                while (client && (uint64_t)client->fd != poll[i].fd)
                    client = client->next;
                /* An earlier entry of this batch may have retired it. */
                if (client && client->retiring)
                    status = 0;
                else if (client) {
                    if (poll[i].revents & PACHA_FD_EVENT_HANGUP)
                        status = filed_client_release(rt, client);
                    else {
                        rt->actor = client;
                        status = filed_receive(rt, client->fd);
                    }
                } else {
                    {
                        struct filed_lease **cursor = &rt->leases;
                        while (*cursor && (uint64_t)(*cursor)->fd != poll[i].fd)
                            cursor = &(*cursor)->next;
                        if (*cursor) {
                            struct filed_lease *lease = *cursor;
                            if (poll[i].revents & PACHA_FD_EVENT_HANGUP) {
                                status = retire_lease(rt, lease);
                                if (!status) {
                                    *cursor = lease->next;
                                    free(lease);
                                }
                            } else
                                status = lease_receive(rt, lease);
                        }
                    }
                }
            }
            /* A control reply can report a partial queue release while receive
             * itself succeeds. Never touch another ready fd in that retired
             * storage generation, including entries from this same batch. */
            if (!rt->storage_generation)
                break;
            if (status && status != PACHA_ERR_EMPTY && status != PACHA_ERR_NOT_READY &&
                status != PACHA_ERR_CLOSED)
                break;
            status = 0;
        }
        rt->actor = NULL;
        free(poll);
        if (status)
            return status;
        if (!rt->storage_generation) {
            filed_snapshot_cache_clear(&rt->snapshots);
            return -EIO;
        }
    }
}
#ifdef FILED_INTERNAL_MICROBENCH
/* Include beside the static dispatch functions so the test exercises them
 * without adding a public entry point or a diagnostic wire operation. */
#include "../../tests/internal_microbench.inc"
#endif
