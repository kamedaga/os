/* SPDX-License-Identifier: MIT */
#include "driver.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/random.h>
#include <errno.h>
#include <kobox2/gpu_session.h>

#include "../drm_reply.h"
#include "../../kobox2_adapter/gpu_query_message.h"
#include <string.h>

#include "window.h"
#include "../../kobox2_adapter/gpu_event_message.h"

enum { COMPLETION = 6, RENDER = 7, PRIMARY = 8 };
struct mapping {
    struct mapping *next;
    uint64_t id;
};

/* SCM_RIGHTS で共有する Linux の open file description。
 * 各クライアントの ioctl 入出力用メモリと呼出端は共有しない。 */
struct drm_session {
    struct mapping *mappings;
    int primary, event_tx;
    unsigned refs;
    uint64_t id;
};

struct file {
    struct drm_session *drm;
    struct gpu_import_ticket ticket;
    int import_pending;
    int port;
    uint64_t cookie;
    struct gpu_window *window;
};

static struct gpu_driver driver = {.session = PH_STORAGE_SESSION_INIT};
static struct file files[GPUD_GPU_NATIVE_SESSION_LIMIT];
static int events;
static uint64_t sequence = PRIMARY;

struct fence {
    struct fence *next;
    uint64_t session, correlation;
    int writer;
};
static struct fence *pending;
static uint64_t last_event;
static uint64_t completed;

/* io.write のリストはバイト列そのものではなく pacha_range の配列。 */
static int64_t write_notification(int fd, const void *data, size_t bytes)
{
    struct pacha_range range = {(uintptr_t)data, bytes};
    return pacha_sys_io_write(fd, (struct pacha_list){(uintptr_t)&range, 1});
}

static void finish(struct fence *f, int success)
{
    /* 読取り端はアプリが先に閉じてもよい。失敗時にはEOFだけを通知する。 */
    if (success) {
        unsigned char value = 1;
        write_notification(f->writer, &value, sizeof value);
    }
    pacha_sys_fd_close(f->writer);
    free(f);
}

static int validate_event_records(const unsigned char *data, size_t bytes)
{
    size_t offset = 0;
    while (offset < bytes) {
        uint32_t header[2];
        if (bytes - offset < sizeof header) return -EPROTO;
        memcpy(header, data + offset, sizeof header);
        if (header[1] < sizeof header || header[1] > bytes - offset) return -EPROTO;
        offset += header[1];
    }
    return 0;
}

static int completions(void)
{
    unsigned char bytes[GPUD_GPU_CHANNEL_PAGE];
    for (;;) {
        size_t size;
        int n = gpud_gpu_rpc_next_event(&driver.rpc, bytes, sizeof bytes, &size);
        if (n <= 0) return n;
        struct ph_gpu_drm_event_message event = {0};
        if (ph_gpu_drm_event_decode(bytes, size, driver.session.ipc.generation, &event) ||
            event.sequence <= last_event ||
            (event.fences ? (event.data_size % PH_GPU_FENCE_RECORD_BYTES)
                          : validate_event_records(event.data, event.data_size))) {
            fprintf(stderr, "gpud: bad event seq=%llu last=%llu fences=%u sz=%zu\n",
                    (unsigned long long)event.sequence, (unsigned long long)last_event,
                    event.fences, event.data_size);
            return -EPROTO;
        }
        last_event = event.sequence;
        /* 通常 DRM イベント（page-flip 等）は該当セッションの event pipe へ配送する。 */
        if (!event.fences) {
            if (!event.data_size) continue;
            for (size_t i = 0; i < GPUD_GPU_NATIVE_SESSION_LIMIT; ++i) {
                struct file *file = &files[i];
                if (!file->cookie || file->drm->id != event.session_id || file->drm->event_tx < 0)
                    continue;
                int64_t n = write_notification(file->drm->event_tx, event.data, event.data_size);
                if (n != (int64_t)event.data_size) {
                    /* 完了通知を失ったまま次の flip を待たせない。該当する端点だけを閉じる。 */
                    if (n != PACHA_CLOSED)
                        fprintf(stderr, "gpud: DRM event write failed (%ld/%zu)\n",
                                (long)n, (size_t)event.data_size);
                    pacha_sys_fd_close(file->drm->event_tx);
                    file->drm->event_tx = -1;
                }
                break;
            }
            continue;
        }
        for (size_t i = 0; i < event.data_size; i += PH_GPU_FENCE_RECORD_BYTES) {
            const unsigned char *record = event.data + i;
            uint64_t session = ph_gpu_event_load_u64(record);
            uint64_t id = ph_gpu_event_load_u64(record + 8);
            int status = (int32_t)ph_gpu_event_load_u32(record + 16);
            if (!status || status > 1 || status < -4095 || ph_gpu_event_load_u32(record + 20)) {
                fprintf(stderr, "gpud: bad fence status=%d session=%llu id=%llu\n",
                        status, (unsigned long long)session, (unsigned long long)id);
                return -EPROTO;
            }
            struct fence **link = &pending;
            while (*link && ((*link)->session != session || (*link)->correlation != id))
                link = &(*link)->next;
            if (!*link) {
                fprintf(stderr, "gpud: unknown fence session=%llu id=%llu status=%d\n",
                        (unsigned long long)session, (unsigned long long)id, status);
                return -EPROTO;
            }
            struct fence *f = *link;
            *link = f->next;
            if (status != 1) fprintf(stderr, "GPU fence error %d\n", status);
            else if (!completed++) fprintf(stderr, "gpud: fence completed\n");
            finish(f, status == 1);
        }
    }
}

static size_t encode_command(struct gpu_driver *gpu, int queue,
                             const struct gpud_drm_translation *plan, unsigned char **out)
{
    size_t req_offset = queue == GPUD_GPU_QUEUE_DISPLAY ?
        GPUD_GPU_DISPLAY_REQUEST_OFFSET : GPUD_GPU_REQUEST_OFFSET;
    kb2_protocol_message_envelope_t envelope = {
        .protocol_id = KB2_GPU_PROTOCOL_ID, .opcode = KB2_GPU_OPCODE_COMMAND,
        .generation = gpu->session.ipc.generation, .correlation_id = ++gpu->sequence,
        .payload_length = plan->command_size,
    };
    unsigned char *bytes = gpu->rpc.mapping + req_offset;
    size_t size = KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE + plan->command_size;
    size_t req_cap = queue == GPUD_GPU_QUEUE_DISPLAY ?
        2048u : GPUD_GPU_OUTPUT_OFFSET - GPUD_GPU_REQUEST_OFFSET;
    if (size > req_cap ||
        kb2_protocol_message_envelope_encode(bytes, size, &envelope)) return 0;
    memcpy(bytes + KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE, plan->command, plan->command_size);
    *out = bytes;
    return size;
}

/* チャネルの所有者だけが変換と応答を直列に処理する。
 * 共有窓の内容は一度だけ読み、検査後にクライアントから再取得しない。 */
static int query(struct file *file, int *memory, uint64_t *rights)
{
    struct gpu_driver *gpu = &driver;
    static gpud_drm_ioctl_request_t request;
    const size_t header = offsetof(gpud_drm_ioctl_request_t, data);
    memcpy(&request, &file->window->ioctl, header);
    if (request.data_size > sizeof request.data) return -EINVAL;
    if (request.data_size) memcpy(request.data, file->window->ioctl.data, request.data_size);
    int display = request.request == GPUD_DRM_IOCTL_SET_MASTER ||
        request.request == GPUD_DRM_IOCTL_DROP_MASTER ||
        request.request == GPUD_DRM_IOCTL_GET_MAGIC ||
        request.request == GPUD_DRM_IOCTL_AUTH_MAGIC ||
        request.request == GPUD_DRM_IOCTL_MODE_GETCRTC ||
        request.request == GPUD_DRM_IOCTL_MODE_GETPROPERTY ||
        request.request == GPUD_DRM_IOCTL_MODE_OBJ_GETPROPERTIES ||
        request.request == GPUD_DRM_IOCTL_MODE_GETPROPBLOB ||
        request.request == GPUD_DRM_IOCTL_MODE_GETPLANERESOURCES ||
        request.request == GPUD_DRM_IOCTL_MODE_GETPLANE ||
        request.request == GPUD_DRM_IOCTL_MODE_CREATE_DUMB ||
        request.request == GPUD_DRM_IOCTL_MODE_MAP_DUMB ||
        request.request == GPUD_DRM_IOCTL_MODE_DESTROY_DUMB ||
        request.request == GPUD_DRM_IOCTL_MODE_DIRTYFB ||
        request.request == GPUD_DRM_IOCTL_MODE_CURSOR ||
        request.request == GPUD_DRM_IOCTL_MODE_CURSOR2 ||
        request.request == GPUD_DRM_IOCTL_MODE_GETENCODER ||
        request.request == GPUD_DRM_IOCTL_MODE_ADDFB2 ||
        request.request == GPUD_DRM_IOCTL_MODE_RMFB ||
        request.request == GPUD_DRM_IOCTL_MODE_GETRESOURCES ||
        request.request == GPUD_DRM_IOCTL_MODE_GETCONNECTOR ||
        request.request == GPUD_DRM_IOCTL_MODE_ADDFB ||
        request.request == GPUD_DRM_IOCTL_MODE_PAGE_FLIP ||
        request.request == GPUD_DRM_IOCTL_MODE_SETCRTC;
    if (display && !file->drm->primary) return -EACCES;
    if (!display && request.request != GPU_VERSION && request.request != GPU_GET_CAP &&
        request.request != GPU_GEM_CLOSE && request.request != GPU_SET_CAP &&
        request.request != GPUD_DRM_IOCTL_VIRTGPU_GET_CAPS &&
        request.request != GPUD_DRM_IOCTL_VIRTGPU_GETPARAM &&
        request.request != GPUD_DRM_IOCTL_VIRTGPU_RESOURCE_CREATE &&
        request.request != GPUD_DRM_IOCTL_VIRTGPU_EXECBUFFER &&
        request.request != GPUD_DRM_IOCTL_VIRTGPU_WAIT &&
        request.request != GPUD_DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST &&
        request.request != GPUD_DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST &&
        request.request != GPUD_DRM_IOCTL_VIRTGPU_RESOURCE_INFO &&
        request.request != GPUD_DRM_IOCTL_VIRTGPU_MAP) return -ENOTTY;
    int submit = request.request == GPUD_DRM_IOCTL_VIRTGPU_EXECBUFFER;
    int input = submit || request.request == GPUD_DRM_IOCTL_MODE_DIRTYFB;
    if (!input && request.request != GPUD_DRM_IOCTL_VIRTGPU_GET_CAPS &&
        request.request != GPUD_DRM_IOCTL_MODE_GETPROPBLOB && request.aux_size)
        return -EINVAL;
    if (request.aux_size > sizeof file->window->aux || request.handle) return -EINVAL;
    request.handle = file->cookie;
    const struct gpud_drm_binding binding = {
        .generation = gpu->session.ipc.generation, .frontend_handle = file->cookie,
        .session_id = file->drm->id, .profile_kind = KB2_GPU_PROFILE_VIRGL,
    };
    static struct gpud_drm_translation plan;
    int rc = gpud_drm_ioctl_encode(&plan, &binding, &request, PH_GPU_QUERY_OUTPUT_REGION);
    if (rc) return rc;
    int queue = plan.queue_class == KB2_GPU_QUEUE_DISPLAY ?
        GPUD_GPU_QUEUE_DISPLAY : GPUD_GPU_QUEUE_EXECUTION;
    unsigned char *bytes;
    size_t size = encode_command(gpu, queue, &plan, &bytes);
    if (!size) return -EINVAL;
    unsigned char *aux = gpu->rpc.mapping + GPUD_GPU_AUX_OFFSET;
    if (plan.staged_input_size) {
        if (request.aux_size || plan.staged_input_size > GPUD_GPU_AUX_CAPACITY) return -EINVAL;
        memcpy(aux, plan.staged_input, plan.staged_input_size);
    } else if (input) memcpy(aux, file->window->aux, request.aux_size);
    else memset(aux, 0, request.aux_size);
    static unsigned char reply[PH_GPU_QUERY_PAGE];
    size_t length;
    struct fence *fence = NULL;
    if (request.fd_flags) {
        if (request.fd_flags != GPUD_DRM_IOCTL_FD_OUTPUT_NOTIFY || !submit) return -EINVAL;
        fence = malloc(sizeof *fence);
        if (!fence) return -ENOMEM;
        struct pacha_pair ends;
        struct pacha_pair_create pipe = {{{PACHA_NO_FD, 0, GPU_FENCE | PACHA_R_TRANSFER}, 8}, PACHA_R_WRITE};
        if (pacha_sys_io_pipe(pipe, &ends)) { free(fence); return -EMFILE; }
        *memory = ends.first;
        *rights = GPU_FENCE;
        *fence = (struct fence){pending, file->drm->id, gpu->sequence, ends.second};
    }
    rc = gpud_gpu_rpc_call(&gpu->rpc, queue, bytes, size,
                           reply, sizeof reply, &length);
    if (!rc) rc = gpud_drm_ioctl_reply(&request, &plan, gpu->sequence, reply, length,
                              gpu->rpc.mapping + GPUD_GPU_OUTPUT_OFFSET,
                              request.request == GPU_GET_CAP || request.request == GPU_GEM_CLOSE ||
                              request.request == GPU_SET_CAP ? 0 : PH_GPU_QUERY_PAGE);
    if (fence) {
        if (rc) finish(fence, 0);
        else pending = fence;
    }
    if (rc) return rc;
    if (plan.mapping_id) {
        struct ph_ipc_fd view;
        rc = gpud_gpu_rpc_take_mapping(&gpu->rpc, gpu->sequence, plan.mapping_exchange, &view);
        if (rc) return rc;
        *memory = view.fd;
        struct mapping *entry = malloc(sizeof *entry);
        if (!entry) {
            rc = gpud_gpu_rpc_release_mapping(&gpu->rpc, ++gpu->sequence, plan.mapping_id);
            return rc ? rc : -ENOMEM;
        }
        *entry = (struct mapping){file->drm->mappings, plan.mapping_id};
        file->drm->mappings = entry;
    }
    request.handle = 0;
    if (request.data_size > sizeof request.data) return -EPROTO;
    memcpy(&file->window->ioctl, &request, header);
    if (request.data_size) memcpy(file->window->ioctl.data, request.data, request.data_size);
    if (!input) memcpy(file->window->aux, aux, request.aux_size);
    return 0;
}

static int watch(int fd, uint64_t cookie)
{
    return ph_wait_set_control(events, PH_WATCH_ADD, fd,
                               PH_WATCH_READABLE | PH_WATCH_PEER_CLOSED, cookie);
}

/* dma-buf の所有者はこの端点。最後の受信者が閉じるまで Linux の
 * エクスポートを保持する。sandbox のトークンをゲストには公開しない。 */
struct prime {
    struct prime *next;
    int port, view;
    uint64_t cookie, token;
};
static struct prime *primes;

static int prime_command(struct file *file, struct gpu_prime_handle *arg, uint64_t *token)
{
    struct gpu_driver *gpu = &driver;
    const struct gpud_drm_binding binding = {
        .generation = gpu->session.ipc.generation, .frontend_handle = file->cookie,
        .session_id = file->drm->id, .profile_kind = KB2_GPU_PROFILE_VIRGL,
    };
    static struct gpud_drm_translation plan;
    int importing = *token != 0;
    int rc = importing ? gpud_drm_prime_import_encode(&plan, &binding, *token)
                       : gpud_drm_prime_export_encode(&plan, &binding, arg->handle, arg->flags);
    if (rc) return rc;
    unsigned char *bytes;
    size_t size = encode_command(gpu, GPUD_GPU_QUEUE_EXECUTION, &plan, &bytes);
    if (!size) return -EINVAL;
    static unsigned char reply[PH_GPU_QUERY_PAGE];
    size_t length;
    rc = gpud_gpu_rpc_call(&gpu->rpc, GPUD_GPU_QUEUE_EXECUTION, bytes, size,
                           reply, sizeof reply, &length);
    if (rc) return rc;
    if (importing)
        return gpud_drm_prime_import_reply(&plan, *token, gpu->sequence, reply, length, &arg->handle);
    return gpud_drm_prime_export_reply(&plan, arg->handle, arg->flags, gpu->sequence, reply, length, token);
}

static int release_prime(struct prime *p)
{
    pacha_sys_fd_close(p->port);
    if (p->view >= 0) pacha_sys_fd_close(p->view);
    int rc = p->token ? gpud_gpu_rpc_release_mapping(&driver.rpc, ++driver.sequence, p->token) : 0;
    free(p);
    return rc;
}

static int export_prime(struct file *file, int *client)
{
    struct gpu_prime_handle arg;
    memcpy(&arg, file->window->ioctl.data, sizeof arg);
    if (sequence == UINT64_MAX) return -ENFILE;
    struct prime *p = calloc(1, sizeof *p);
    if (!p) return -ENOMEM;
    struct pacha_pair pair;
    if (ipc_pair(4, PACHA_R_RECV | PACHA_R_WAIT, GPU_CLIENT, &pair)) {
        free(p);
        return -EMFILE;
    }
    p->port = pair.first;
    p->view = -1;
    p->cookie = ++sequence;
    int rc = watch(p->port, p->cookie);
    if (!rc) rc = prime_command(file, &arg, &p->token);
    if (!rc) {
        struct ph_ipc_fd view;
        rc = gpud_gpu_rpc_take_dma_buf(&driver.rpc, driver.sequence, p->token, &view);
        if (!rc) p->view = view.fd;
    }
    if (rc) {
        pacha_sys_fd_close(pair.second);
        int error = release_prime(p);
        return error ? error : rc;
    }
    p->next = primes;
    primes = p;
    *client = pair.second;
    return 0;
}

/* インポートには対象 DRM ファイルと dma-buf の両方の呼出権限が必要。
 * ファイルの端点から一度限りの値を取得し、dma-buf の端点に渡す。 */
static int prepare_import(struct file *file)
{
    struct gpu_import_ticket ticket;
    if (getrandom(&ticket, sizeof ticket, 0) != sizeof ticket) return -EIO;
    file->ticket = ticket;
    file->import_pending = 1;
    memcpy(file->window->aux, &ticket, sizeof ticket);
    return 0;
}

static int import_prime(struct prime *p, const struct pacha_message *msg)
{
    if (msg->count || msg->size != sizeof(struct gpu_import_ticket)) return -EINVAL;
    for (size_t i = 0; i < GPUD_GPU_NATIVE_SESSION_LIMIT; ++i) {
        struct file *file = &files[i];
        if (!file->import_pending || memcmp(msg->data, &file->ticket, sizeof file->ticket)) continue;
        file->import_pending = 0;
        struct gpu_prime_handle arg = {0};
        int rc = prime_command(file, &arg, &p->token);
        if (!rc) memcpy(file->window->ioctl.data, &arg.handle, sizeof arg.handle);
        return rc;
    }
    return -EACCES;
}

static int serve_prime(struct prime *p)
{
    struct ipc_inbox in = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, 0};
    int rc = ipc_receive(p->port, limit, &in);
    if (rc == PACHA_AGAIN || rc == PACHA_CLOSED) return 0;
    if (rc) return rc;
    if (in.delivery.reply >= 0) {
        int result = import_prime(p, &in.delivery.message);
        struct pacha_message reply;
        ipc_message(&reply, &result, sizeof result);
        ipc_reply(&in, &reply);
    }
    ipc_release(&in);
    return 0;
}

static int retire(struct file *file)
{
    int rc = pacha_sys_fd_close(file->port);
    int unmapped = gpu_unmap(file->window);
    struct drm_session *drm = file->drm;
    *file = (struct file){0};
    if (--drm->refs) return rc ? rc : unmapped;
    if (drm->event_tx >= 0) pacha_sys_fd_close(drm->event_tx);
    /* 先に全ての別名を失効させてからLinuxファイルを閉じる。 */
    while (drm->mappings) {
        struct mapping *entry = drm->mappings;
        int released = gpud_gpu_rpc_release_mapping(&driver.rpc, ++driver.sequence, entry->id);
        if (!rc) rc = released;
        drm->mappings = entry->next;
        free(entry);
    }
    int closed = gpu_session(&driver, 0, &drm->id);
    free(drm);
    return rc ? rc : unmapped ? unmapped : closed;
}

/* primaryへのアクセスは専用の呼出端で制御する。クライアントから
 * デバイス番号や他のセッションの識別子を受け付けない。 */
static int open_file(int listener, struct pacha_pair *pair, int *memory,
                     int want_events, int *event_rx, struct drm_session *drm)
{
    struct file *file = NULL;
    for (size_t i = 0; i < GPUD_GPU_NATIVE_SESSION_LIMIT; ++i) {
        if (!files[i].cookie) {
            file = &files[i];
            break;
        }
    }
    if (!file || sequence == UINT64_MAX) return -ENFILE;
    struct pacha_alloc alloc = {{PACHA_NO_FD, 0, GPU_DATA | PACHA_R_TRANSFER}, GPU_WINDOW};
    *memory = pacha_sys_memory_create(alloc);
    if (*memory < 0) return -ENOMEM;
    if (ipc_pair(4, PACHA_R_RECV | PACHA_R_WAIT, GPU_CLIENT, pair)) return -ENFILE;
    struct pacha_pair evpipe = {-1, -1};
    if (want_events) {
        struct pacha_pair_create pipe = {
            {{PACHA_NO_FD, 0, GPU_FENCE | PACHA_R_TRANSFER}, 4096}, PACHA_R_WRITE,
        };
        if (pacha_sys_io_pipe(pipe, &evpipe)) return -EMFILE;
    }
    struct gpu_window *window = gpu_map(*memory);
    if (!window) {
        if (evpipe.first >= 0) pacha_sys_fd_close(evpipe.first);
        if (evpipe.second >= 0) pacha_sys_fd_close(evpipe.second);
        return -ENOMEM;
    }
    uint64_t cookie = ++sequence;
    int rc = watch(pair->first, cookie);
    if (!rc && !drm) {
        drm = calloc(1, sizeof *drm);
        if (!drm) rc = -ENOMEM;
        else {
            drm->primary = listener == PRIMARY;
            drm->event_tx = evpipe.second;
            rc = gpu_session(&driver, drm->primary ? KB2_GPU_NODE_PRIMARY : KB2_GPU_NODE_RENDER,
                             &drm->id);
            if (rc) free(drm);
        }
    }
    if (rc) {
        if (evpipe.first >= 0) pacha_sys_fd_close(evpipe.first);
        if (evpipe.second >= 0) pacha_sys_fd_close(evpipe.second);
        gpu_unmap(window);
        return rc;
    }
    ++drm->refs;
    *file = (struct file){
        .port = pair->first,
        .drm = drm,
        .cookie = cookie,
        .window = window,
    };
    *event_rx = evpipe.first;
    pair->first = PACHA_NO_FD;
    return 0;
}

static int serve(int fd, struct file *file)
{
    struct ipc_inbox in = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, 0};
    int rc = ipc_receive(fd, limit, &in);
    if (rc == PACHA_AGAIN || rc == PACHA_CLOSED) return 0;
    if (rc) return rc;
    struct pacha_pair pair = {-1, -1};
    int memory = -1, event_rx = -1;
    uint64_t rights = GPU_DATA;
    int result = -EINVAL;
    unsigned char tag = 0;
    if (in.delivery.message.size == 1) memcpy(&tag, in.delivery.message.data, 1);
    if (in.delivery.reply >= 0 && !in.delivery.message.count) {
        if (!file && (!in.delivery.message.size || tag == GPU_OPEN_EVENTS))
            result = open_file(fd, &pair, &memory, tag == GPU_OPEN_EVENTS, &event_rx, NULL);
        else if (file && tag == (file->drm->primary ? GPU_ALIAS_PRIMARY : GPU_ALIAS_RENDER))
            result = open_file(fd, &pair, &memory, 0, &event_rx, file->drm);
        else if (file && tag == GPU_PRIME_EXPORT) {
            rights = GPU_CLIENT;
            result = export_prime(file, &memory);
        } else if (file && tag == GPU_PRIME_PREPARE_IMPORT)
            result = prepare_import(file);
        else if (file && !in.delivery.message.size)
            result = query(file, &memory, &rights);
    }
    struct pacha_message answer;
    ipc_message(&answer, &result, sizeof result);
    if (!result && memory >= 0) {
        if (pair.second >= 0) ipc_attach(&answer, pair.second, GPU_CLIENT);
        ipc_attach(&answer, memory, rights);
        if (!file && event_rx >= 0) ipc_attach(&answer, event_rx, GPU_FENCE | PACHA_R_TRANSFER);
    }
    /* 返信が取り消された場合も最後の呼出端を閉じればPEER_CLOSEDで回収できる。 */
    if (in.delivery.reply >= 0) ipc_reply(&in, &answer);
    ipc_release(&in);
    if (pair.first >= 0) pacha_sys_fd_close(pair.first);
    if (pair.second >= 0) pacha_sys_fd_close(pair.second);
    if (memory >= 0) pacha_sys_fd_close(memory);
    if (event_rx >= 0) pacha_sys_fd_close(event_rx);
    return driver.rpc.error;
}

static int run(void)
{
    int rc = watch(RENDER, RENDER);
    if (!rc) rc = watch(PRIMARY, PRIMARY);
    if (!rc) rc = watch(driver.session.ipc.fd, COMPLETION);
    if (!rc) rc = capsule_ready();
    while (!rc) {
        /* RPC待機中にもイベント通知を取り込むため、再待機の前に必ず確認する。 */
        if (driver.rpc.event_notification && (rc = completions())) break;
        struct ph_wait_event event;
        int n = ph_wait_set_next(events, &event, 1, PACHA_FOREVER);
        if (n < 0) return n;
        if (!n) continue;
        int closed = event.events & PH_WATCH_PEER_CLOSED;
        if (event.cookie == COMPLETION) {
            rc = closed ? -EIO : completions();
            continue;
        }
        if (event.cookie == RENDER || event.cookie == PRIMARY) {
            if (closed) return 0;
            rc = serve(event.cookie, NULL);
            continue;
        }
        struct prime **link = &primes;
        while (*link && (*link)->cookie != event.cookie) link = &(*link)->next;
        if (*link) {
            struct prime *p = *link;
            if (closed) {
                *link = p->next;
                rc = release_prime(p);
            } else rc = serve_prime(p);
            continue;
        }
        for (size_t i = 0; i < GPUD_GPU_NATIVE_SESSION_LIMIT; ++i) {
            struct file *file = &files[i];
            if (file->cookie != event.cookie) continue;
            rc = closed ? retire(file) : serve(file->port, file);
            break;
        }
    }
    return rc;
}

int main(void)
{
    int rc = gpu_driver_open(&driver);
    if (!rc) rc = ph_reserve_fds(GPUD_GPU_NATIVE_SESSION_LIMIT + PACHA_IPC_FDS + 6);
    if (!rc) {
        events = ph_wait_set_open();
        rc = events < 0 ? events : run();
        while (primes) {
            struct prime *p = primes;
            primes = p->next;
            int error = release_prime(p);
            if (!rc) rc = error;
        }
        for (size_t i = 0; i < GPUD_GPU_NATIVE_SESSION_LIMIT; ++i) {
            if (!files[i].cookie) continue;
            int error = retire(&files[i]);
            if (!rc) rc = error;
        }
        ph_wait_set_close(events);
    }
    while (pending) {
        struct fence *f = pending;
        pending = f->next;
        finish(f, 0);
    }
    int closed = gpu_driver_close(&driver);
    fprintf(stderr, "gpud: status=%d shutdown=%d rpc_err=%d rpc_line=%u\n",
            rc, closed, driver.rpc.error, driver.rpc.failure_line);
    return rc || closed;
}
