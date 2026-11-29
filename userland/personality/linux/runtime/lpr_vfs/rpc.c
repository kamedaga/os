#include "../lpr_filed_internal.h"
#include "rpc.h"
#include "control_cache.h"
#include "session.h"
#include "diagnostic.h"
#include "../lpr_common/boot_diagnostic.h"
#include <filed/inline_control.h>

#ifdef PH_FS_CHANNEL_PROFILE
void ph_fs_channel_profile(uint32_t opcode, const uint64_t cycles[4],
    unsigned notifications, unsigned waits)
{
    /* The FS session serializes these counters. Emit once per 1024 calls,
     * outside the measured partition, instead of logging every doorbell. */
    static uint64_t rows[3][7];
    unsigned index;
    if (opcode == KB2_FILESYSTEM_OP_STATX) index = 0;
    else if (opcode == KB2_FILESYSTEM_OP_PREAD) index = 1;
    else if (opcode == KB2_FILESYSTEM_OP_PWRITE) index = 2;
    else return;
    uint64_t *row = rows[index];
    ++row[0];
    for (unsigned i = 0; i < 4; ++i) row[i + 1] += cycles[i];
    row[5] += notifications;
    row[6] += waits;
    if (row[0] != 1024) return;
    char line[192] = "[fs-ring]";
    unsigned n = 9;
    const uint64_t values[] = {lpr_linux_current_pid, opcode, row[0],
        row[1], row[2], row[3], row[4], row[5], row[6]};
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        line[n++] = ' ';
        for (int shift = 60; shift >= 0; shift -= 4)
            line[n++] = "0123456789abcdef"[(values[i] >> shift) & 15];
    }
    line[n++] = '\n';
    (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_LOG, (uint64_t)(uintptr_t)line, n);
    for (unsigned i = 0; i < 7; ++i) row[i] = 0;
}
#endif

#if defined(PH_FS_CHANNEL_PROFILE) && defined(PH_FS_CHANNEL_TRACE)
void ph_fs_channel_trace(uint64_t channel, uint32_t opcode, uint64_t sequence,
    uint64_t publish, uint64_t completion)
{
    if ((sequence & 255) || (opcode != KB2_FILESYSTEM_OP_STATX &&
        opcode != KB2_FILESYSTEM_OP_PREAD && opcode != KB2_FILESYSTEM_OP_PWRITE)) return;
    char line[144] = "[fs-client-trace]";
    unsigned n = 17;
    const uint64_t values[] = {channel, lpr_linux_current_pid, opcode,
        sequence, publish, completion};
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        line[n++] = ' ';
        for (int shift = 60; shift >= 0; shift -= 4)
            line[n++] = "0123456789abcdef"[(values[i] >> shift) & 15];
    }
    line[n++] = '\n';
    (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_LOG, (uint64_t)(uintptr_t)line, n);
}
#endif

#ifdef PH_FS_CHANNEL_DIAGNOSTICS
void ph_fs_channel_diagnostic(unsigned stage, int status, uint64_t value)
{
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_fs_emit(stage == 26 ? "fs.queue.publish" : "fs.queue.error",
        value, stage, 0, status, 0);
#else
    lpr_fs_diag(stage, status, value);
#endif
}
#endif

static int64_t path_bytes(const char *path, uint64_t *bytes)
{
    *bytes = 0;
    if (!path) return 0;
    /* This is Linux's PATH_MAX, not an inline transport capacity. Linux
     * cannot accept a pathname whose terminating NUL is beyond this point. */
    const size_t length = lpr_strnlen(path, 4096u);
    if (length == 4096u) return -LPR_LINUX_ENAMETOOLONG;
    *bytes = length + 1u;
    return 0;
}

static void stamp_request(kb2_fs_request_t *request)
{
    if (!request->generation) request->generation = 1;
    request->sequence = lpr_next_request_id(&lpr_request_id);
    request->client = request->credential_generation = 0;
}

static int64_t call_direct(kb2_fs_request_t *request,
    const struct lpr_fs_buffer *input, unsigned input_count, kb2_fs_response_t *response,
    const struct lpr_fs_buffer *output, unsigned output_count)
{
    size_t used = 0;
    lpr_boot_diagnostic_fs_emit("fs.queue.call", request->opcode, request->sequence, 0, 0, 0);
    int64_t status = lpr_fs_session_call(request, input, input_count, response, output, output_count, &used);
    lpr_boot_diagnostic_fs_emit("fs.queue.return", request->opcode, request->sequence, used, status, 0);
    if (status) lpr_fs_diag(11, status, request->opcode);
    else status = response->result;
    return status;
}

int64_t lpr_fs_call_buffers(kb2_fs_request_t *request,
    const struct lpr_fs_buffer *input, unsigned input_count, kb2_fs_response_t *response,
    const struct lpr_fs_buffer *output, unsigned output_count)
{
    if (!request || !response || (request->opcode != KB2_FILESYSTEM_OP_READ &&
        request->opcode != KB2_FILESYSTEM_OP_WRITE)) return -LPR_LINUX_EINVAL;
    if (lpr_fs_session_terminal()) return -LPR_LINUX_EIO;
    lpr_boot_diagnostic_fs_begin();
    int64_t status = lpr_filed_endpoint_ready();
    if (!status) {
        stamp_request(request);
        status = call_direct(request, input, input_count, response, output, output_count);
    }
    lpr_boot_diagnostic_fs_end(1);
    return status;
}

static int64_t call_control_inline(kb2_fs_request_t *request,
    kb2_fs_response_t *response, pacha_fd_t transfer, pacha_fd_t *returned)
{
    struct pacha_ipc_msg message;
    filed_control_request_encode(request, &message);
    const int duplicate = request->opcode == KB2_FILESYSTEM_OP_TRANSFER_DUP;
    struct pacha_ipc_fd grant = {.fd=(uint64_t)transfer,
        .rights=PACHA_FD_RIGHT_INSPECT|PACHA_FD_RIGHT_CLOSE|PACHA_FD_RIGHT_SEND|
            PACHA_FD_RIGHT_RECV|PACHA_FD_RIGHT_WAIT|PACHA_FD_RIGHT_POLL};
    if (duplicate) { message.fds=&grant; message.fd_count=1; }
    struct pacha_ipc_fd received[3] = {{0}};
    struct pacha_ipc_msg completion = {.fds = received, .fd_capacity = duplicate ? 0 : 3};
    int64_t status = lpr_native_ipc_call_wait(lpr_filed_client_fd,
        &message, &completion, NULL);
    if (status) status = lpr_pacha_status_to_errno(status);
    else if (completion.word0 != (FILED_CONTROL_INLINE | request->opcode) ||
        (request->opcode == KB2_FILESYSTEM_OP_FILE_VMO ?
            completion.word3 > FILED_FILE_VMO_PAGER : completion.word3 != 0) ||
        completion.fd_count != (duplicate || (int64_t)completion.word1 < 0 ? 0u : 1u) ||
        (duplicate && (int64_t)completion.word1 >= 0 && !completion.word2))
        status = -LPR_LINUX_EIO;
    else {
        *response = (kb2_fs_response_t){.opcode = request->opcode,
            .generation = request->generation, .sequence = request->sequence,
            .result = (int64_t)completion.word1, .handle = completion.word2,
            .service = (uint32_t)completion.word3};
        status = response->result;
        if (!duplicate && status >= 0 && received[0].fd >= 16) {
            *returned = (pacha_fd_t)received[0].fd;
            received[0].fd = 0;
        } else if (!duplicate && status >= 0) status = -LPR_LINUX_EIO;
    }
    for (unsigned i = 0; i < 3; ++i)
        if (received[i].fd >= 16)
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, received[i].fd);
    return status;
}

static int64_t call_impl(kb2_fs_request_t *request, const char *path,
    const char *second_path, const void *data, uint64_t data_bytes,
    void *output, uint64_t output_bytes, kb2_fs_response_t *response,
    pacha_fd_t transfer_fd, pacha_fd_t second_transfer_fd, pacha_fd_t *returned_fds, uint64_t returned_capacity)
{
    uint64_t first_bytes, second_bytes;
    if (!request || !response || (!data && data_bytes) || (!output && output_bytes))
        return -LPR_LINUX_EFAULT;
    if (lpr_fs_session_terminal() && request->opcode != KB2_FILESYSTEM_OP_SESSION_DETACH)
        return -LPR_LINUX_EIO;
    if (returned_capacity > 3 || (returned_capacity && !returned_fds))
        return -LPR_LINUX_EINVAL;
    for (uint64_t i = 0; i < returned_capacity; ++i) returned_fds[i] = -1;
    int64_t status = path_bytes(path, &first_bytes);
    if (!status) status = path_bytes(second_path, &second_bytes);
    if (status) return status;
    if (data_bytes > UINT64_MAX - KB2_FILESYSTEM_REQUEST_SIZE - first_bytes - second_bytes ||
        output_bytes > UINT64_MAX - KB2_FILESYSTEM_RESPONSE_SIZE)
        return -LPR_LINUX_EOVERFLOW;
    const uint64_t request_bytes = KB2_FILESYSTEM_REQUEST_SIZE +
        first_bytes + second_bytes + data_bytes;
    const uint64_t reply_bytes = KB2_FILESYSTEM_RESPONSE_SIZE + output_bytes;
    const uint64_t used = request_bytes > reply_bytes ? request_bytes : reply_bytes;
    const uint64_t map_bytes = lpr_page_align_up(used);
    if (!map_bytes) return -LPR_LINUX_EOVERFLOW;
    lpr_boot_diagnostic_fs_begin();
    if (request->opcode >= KB2_FILESYSTEM_OP_OPENAT2)
        lpr_boot_diagnostic_fs_emit("fs.rpc.enter", request->opcode, request->handle,
            map_bytes, 0, 0);
    /* The one retirement request must use the existing authenticated client,
     * never bind a new identity while tearing down the old queue generation. */
    status = request->opcode == KB2_FILESYSTEM_OP_SESSION_DETACH ?
        (lpr_filed_client_fd >= 16 && lpr_filed_endpoint_checked > 0 &&
            lpr_filed_client_id != 0 ? 0 : -LPR_LINUX_EIO) :
        lpr_filed_endpoint_ready();
    if (status) {
        lpr_boot_diagnostic_fs_emit("fs.rpc.endpoint-error", request->opcode, 0, 0, status, 0);
        lpr_boot_diagnostic_fs_end(request->opcode >= KB2_FILESYSTEM_OP_OPENAT2);
        return status;
    }
    stamp_request(request);
    request->path = (kb2_fs_span_t){0};
    request->second_path = (kb2_fs_span_t){0};
    request->groups = (kb2_fs_span_t){0};
    request->data = (kb2_fs_span_t){0};
    if ((request->opcode == KB2_FILESYSTEM_OP_FILE_VMO ||
         request->opcode == KB2_FILESYSTEM_OP_SHARED_FILE_VMO) &&
        request->generation == 1 && request->flags <= 3 && request->mask <= 7 &&
        !request->second_handle && !request->mode && !request->resolve &&
        !request->capabilities && !first_bytes && !second_bytes && !data_bytes &&
        !output_bytes && transfer_fd < 16 && second_transfer_fd < 16 &&
        returned_capacity == 1) {
        status = call_control_inline(request, response, -1, returned_fds);
        lpr_boot_diagnostic_fs_end(1);
        return status;
    }
    /* TRANSFER_DUP carries only a handle and one lease capability. Keep the
     * authenticated endpoint and backend operation, without mapping a second
     * VMO just to transport these fixed operands. */
    if (request->opcode == KB2_FILESYSTEM_OP_TRANSFER_DUP &&
        request->generation == 1 && !request->flags && !request->mask &&
        !request->second_handle && !request->mode && !request->resolve &&
        !request->offset && !request->length && !request->capabilities &&
        !first_bytes && !second_bytes && !data_bytes && !output_bytes &&
        transfer_fd >= 16 && second_transfer_fd < 16 && !returned_capacity) {
        status = call_control_inline(request, response, transfer_fd, NULL);
        lpr_boot_diagnostic_fs_end(1);
        return status;
    }
    uint64_t at = KB2_FILESYSTEM_REQUEST_SIZE;
    if (first_bytes) { request->path = (kb2_fs_span_t){at, first_bytes}; at += first_bytes; }
    if (second_bytes) { request->second_path = (kb2_fs_span_t){at, second_bytes}; at += second_bytes; }
    if (data_bytes) request->data = (kb2_fs_span_t){at, data_bytes};
    uint64_t required_rights;
    if (kb2_fs_request_policy(request, &required_rights) == KB2_FS_OPERATION_DATA) {
        if (transfer_fd >= 16 || second_transfer_fd >= 16 || returned_capacity) status = -LPR_LINUX_EINVAL;
        else {
            /* No pre-admission per-call VMO. Input is assembled directly into
             * the reserved arena, whose whole lifetime is charged by filed. */
            const struct lpr_fs_buffer input[] = {{path, first_bytes}, {second_path, second_bytes},
                {data, data_bytes}};
            const struct lpr_fs_buffer destination = {output, output_bytes};
            status = call_direct(request, input, 3, response, &destination, 1);
        }
        lpr_boot_diagnostic_fs_end(1);
        return status;
    }
    struct lpr_fs_control_lease lease;
    status = lpr_fs_control_acquire(&lease, map_bytes);
    if (status) {
        lpr_boot_diagnostic_fs_end(request->opcode >= KB2_FILESYSTEM_OP_OPENAT2);
        return status;
    }
    const int64_t vmo = lease.fd;
    const int64_t mapped = lease.address;
    uint8_t *wire = (uint8_t *)(uintptr_t)mapped;
    at = KB2_FILESYSTEM_REQUEST_SIZE;
    if (first_bytes) {
        request->path = (kb2_fs_span_t){at, first_bytes};
        lpr_memcpy(wire + at, path, first_bytes);
        at += first_bytes;
    }
    if (second_bytes) {
        request->second_path = (kb2_fs_span_t){at, second_bytes};
        lpr_memcpy(wire + at, second_path, second_bytes);
        at += second_bytes;
    }
    if (data_bytes) {
        request->data = (kb2_fs_span_t){at, data_bytes};
        lpr_memcpy(wire + at, data, data_bytes);
    }
    if (kb2_fs_request_encode(wire, KB2_FILESYSTEM_REQUEST_SIZE,
        request_bytes, request)) {
        status = -LPR_LINUX_EINVAL;
        goto release;
    }
    struct pacha_ipc_fd grants[3] = {{.fd = vmo,
        .rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_MAP_READ |
            PACHA_FD_RIGHT_MAP_WRITE}};
    struct pacha_ipc_fd received[3] = {{0}};
    struct pacha_ipc_msg message = {.word0 = request->opcode,
        .word1 = request_bytes, .word2 = reply_bytes,
        .word3 = request->sequence, .fds = grants, .fd_count = 1};
    if (transfer_fd >= 16) {
        grants[1].fd = (uint32_t)transfer_fd;
        grants[1].rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
            PACHA_FD_RIGHT_SEND | PACHA_FD_RIGHT_RECV | PACHA_FD_RIGHT_WAIT |
            PACHA_FD_RIGHT_POLL;
        message.fd_count = 2;
        if (request->opcode == KB2_FILESYSTEM_OP_EXEC_SELF)
            grants[1].rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_DUP |
                PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SET_FLAGS |
                PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_MAP_READ;
    }
    if (second_transfer_fd >= 16) {
        grants[1].rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_MAP_READ |
            PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER;
        grants[2].fd = (uint32_t)second_transfer_fd;
        grants[2].rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_SEND |
            PACHA_FD_RIGHT_RECV | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL |
            PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER;
        message.fd_count = 3;
    }
    lpr_boot_diagnostic_fs_emit("fs.control.call", request->opcode, request->sequence,
        lpr_filed_client_fd, 0, 0);
    struct pacha_ipc_msg completion = {.fds = received, .fd_capacity = 3};
    lpr_boot_diagnostic_fs_emit("fs.control.wait", request->opcode, request->sequence,
        lpr_filed_client_fd, 0, 0);
    status = lpr_native_ipc_call_wait(lpr_filed_client_fd, &message, &completion, NULL);
    lpr_boot_diagnostic_fs_emit("fs.control.called", request->opcode, request->sequence,
        lpr_filed_client_fd, status ? lpr_pacha_status_to_errno(status) : 0, status);
    lpr_boot_diagnostic_fs_emit("fs.control.received", completion.word0,
        completion.word3, completion.word2,
        status ? lpr_pacha_status_to_errno(status) : (int64_t)completion.word1, status);
    if (status) {
        status = lpr_pacha_status_to_errno(status);
    } else if (completion.word0 != request->opcode ||
        completion.word3 != request->sequence || completion.word2 > reply_bytes ||
        kb2_fs_response_decode(wire, completion.word2, response) ||
        !kb2_fs_response_matches(response, request) ||
        response->data_length > output_bytes ||
        (int64_t)completion.word1 != response->result) {
        status = -LPR_LINUX_EIO;
    } else {
        status = response->result;
        if (response->data_length)
            lpr_memcpy(output, wire + KB2_FILESYSTEM_RESPONSE_SIZE, response->data_length);
        if (completion.fd_count > returned_capacity) {
            status = -LPR_LINUX_EIO;
        } else if (status >= 0) {
            for (uint64_t i = 0; i < completion.fd_count; ++i) {
                returned_fds[i] = (pacha_fd_t)received[i].fd;
                received[i].fd = 0;
            }
        }
    }
    for (unsigned i = 0; i < 3; ++i)
        if (received[i].fd >= 16)
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, received[i].fd);
release:
    lpr_fs_control_release(&lease, status >= 0);
    if (request->opcode >= KB2_FILESYSTEM_OP_OPENAT2)
        lpr_boot_diagnostic_fs_emit("fs.rpc.return", request->opcode, request->sequence, 0, status, 0);
    lpr_boot_diagnostic_fs_end(request->opcode >= KB2_FILESYSTEM_OP_OPENAT2);
    return status;
}

/* An FD magic link followed by a suffix is an anchored path walk. Keep the
 * open directory description pinned until FileD finishes the operation. */
static int64_t proc_fd_path_anchor(const char **path, uint64_t *handle, lpr_fd_pin_t *pin)
{
    uint64_t fd = 0;
    const char *tail = 0;
    if (!lpr_linux_proc_fd_path(*path, &fd, &tail) || !*tail)
        return 0;
    const int64_t status = lpr_filed_fd_binding(fd);
    if (status) return status;
    lpr_fd_arrays_init();
    if (lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)fd, pin))
        return -LPR_LINUX_ENOENT;
    if (pin->ops_id != LPR_FD_OPS_FILED)
        return -LPR_LINUX_ENOTDIR;
    const lpr_filed_backend_t *file = pin->state;
    if ((file->mode & LPR_LINUX_S_IFMT) != LPR_LINUX_S_IFDIR ||
        (file->reserved1 & LPR_FILED_PROC_FD_DIRECTORY))
        return -LPR_LINUX_ENOTDIR;
    *handle = file->handle;
    *path = tail;
    return 0;
}

static __attribute__((noinline)) int64_t call_proc_fd_paths(
    kb2_fs_request_t *request, const char *path,
    const char *second_path, const void *data, uint64_t data_bytes,
    void *output, uint64_t output_bytes, kb2_fs_response_t *response,
    pacha_fd_t transfer_fd, pacha_fd_t *returned_fds, uint64_t returned_capacity)
{
    lpr_fd_pin_t first = {0}, second = {0};
    uint64_t first_handle = request->handle, second_handle = request->second_handle;
    int64_t status;
    if (request->opcode == KB2_FILESYSTEM_OP_SYMLINKAT) {
        /* The first path is the literal symlink target. */
        status = proc_fd_path_anchor(&second_path, &request->handle, &second);
    } else {
        status = proc_fd_path_anchor(&path, &request->handle, &first);
        if (!status)
            status = proc_fd_path_anchor(&second_path, &request->second_handle, &second);
    }
    if (!status)
        status = call_impl(request, path, second_path, data, data_bytes, output,
            output_bytes, response, transfer_fd, -1, returned_fds, returned_capacity);
    request->handle = first_handle;
    request->second_handle = second_handle;
    if (second.state) lpr_fd_unpin(&second);
    if (first.state) lpr_fd_unpin(&first);
    return status;
}

int64_t lpr_fs_call_many(kb2_fs_request_t *request, const char *path,
    const char *second_path, const void *data, uint64_t data_bytes,
    void *output, uint64_t output_bytes, kb2_fs_response_t *response,
    pacha_fd_t transfer_fd, pacha_fd_t *returned_fds, uint64_t returned_capacity)
{
    if (request && ((path && !lpr_strncmp(path, "/proc/", 6u)) ||
        (second_path && !lpr_strncmp(second_path, "/proc/", 6u))))
        return call_proc_fd_paths(request, path, second_path, data, data_bytes,
            output, output_bytes, response, transfer_fd, returned_fds, returned_capacity);
    return call_impl(request, path, second_path, data, data_bytes, output,
        output_bytes, response, transfer_fd, -1, returned_fds, returned_capacity);
}

int64_t lpr_fs_call_attach(kb2_fs_request_t *request, pacha_fd_t vmo, pacha_fd_t doorbell,
    kb2_fs_response_t *response)
{
    return call_impl(request, 0, 0, 0, 0, 0, 0, response, vmo, doorbell, 0, 0);
}

int64_t lpr_fs_call(kb2_fs_request_t *request, const char *path,
    const char *second_path, const void *data, uint64_t data_bytes,
    void *output, uint64_t output_bytes, kb2_fs_response_t *response,
    pacha_fd_t transfer_fd, pacha_fd_t *returned_fd)
{
    return lpr_fs_call_many(request, path, second_path, data, data_bytes,
        output, output_bytes, response, transfer_fd, returned_fd,
        returned_fd ? 1 : 0);
}
