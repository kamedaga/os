#include "pacha/ipc.h"
#include "pacha/launch.h"
#include "pacha/service_abi.h"
#include "pacha/syscall.h"
#include "pacha/log.h"
#include "filed/payload.h"
#include "filed/ipc_protocol.h"
#include "filed_client/client.h"
#include "../../filed_smoke/include/filed_smoke/bootstrap.h"
#include "lpr_supervisor/boot_config.h"
#include "lpr_supervisor/ipc_protocol.h"
#include "personality/linux_lpr.h"
#include "personality/lpr_manifest.h"
#include "pacha/root_handoff.h"
#include "pacha/pressure.h"
#include "pacha/live_bootstrap.h"
#include "pacha/capsule.h"
#include "live_console.h"
#include "storage/bootstrap.h"
#include "netd/boot_config.h"
#include "logd/boot_config.h"
#include "termd/boot_config.h"
#include "termd/ipc_protocol.h"
#include "gpud/boot_config.h"
#include "../../audiod/include/audiod/boot_config.h"
#include "../../powerd/boot_config.h"
#include "inputd/boot_config.h"
#include "usbd/boot_config.h"
#include "../../kobox2_adapter/platform_authority.h"
#include "unixd/ipc_protocol.h"
#include "../../installer/bootstrap.h"

#ifndef SEED0ROOT_DEFAULT_BOOT_PROFILE
#define SEED0ROOT_DEFAULT_BOOT_PROFILE 0u
#endif

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

enum {
    SEED0ROOT_STORAGE_READY_MAGIC = 0x3159445252545330ull,
    SEED0ROOT_PAGE_SIZE = 4096,
    /* Native RPC transfers one request VMO and one bootstrap capability in
     * addition to launch grants. This is the actual IPC transaction budget. */
    SEED0ROOT_NATIVE_MAX_TRANSFER_FDS = PACHA_IPC_MAX_TRANSFER_FDS - 2,
    SEED0ROOT_ELF64_EHDR_BYTES = 64,
    SEED0ROOT_ELF64_PHDR_BYTES = 56,
    SEED0ROOT_ELF_CLASS_64 = 2,
    SEED0ROOT_ELF_DATA_LSB = 1,
    SEED0ROOT_ELF_VERSION_CURRENT = 1,
    SEED0ROOT_ELF_TYPE_EXEC = 2,
    SEED0ROOT_ELF_TYPE_DYN = 3,
    SEED0ROOT_ELF_MACHINE_X86_64 = 0x3e,
    SEED0ROOT_ELF_PT_LOAD = 1,
    SEED0ROOT_ELF_PF_X = 1,
    SEED0ROOT_ELF_PF_W = 2,
    SEED0ROOT_ELF_PF_R = 4,
    SEED0ROOT_AT_NULL = 0,
    SEED0ROOT_AT_PHDR = 3,
    SEED0ROOT_AT_PHENT = 4,
    SEED0ROOT_AT_PHNUM = 5,
    SEED0ROOT_AT_PAGESZ = 6,
    SEED0ROOT_AT_BASE = 7,
    SEED0ROOT_AT_ENTRY = 9,
    SEED0ROOT_AT_UID = 11,
    SEED0ROOT_AT_EUID = 12,
    SEED0ROOT_AT_GID = 13,
    SEED0ROOT_AT_EGID = 14,
    SEED0ROOT_AT_SECURE = 23,
    SEED0ROOT_AT_RANDOM = 25,
    SEED0ROOT_AT_EXECFN = 31,
    SEED0ROOT_TASK_STATE_EXITED = 2,
    SEED0ROOT_BOOT_PROFILE_MEMORY = 1u << 0,
    SEED0ROOT_BOOT_PROFILE_BENCH = 1u << 1,
    SEED0ROOT_BOOT_PROFILE_FS_WRITE = 1u << 2,
    SEED0ROOT_BOOT_PROFILE_LPR = 1u << 3,
    SEED0ROOT_BOOT_PROFILE_LUA = 1u << 4,
    SEED0ROOT_BOOT_PROFILE_DYN_NEEDED = 1u << 5,
    SEED0ROOT_BOOT_PROFILE_CHIBICC = 1u << 6,
    SEED0ROOT_BOOT_PROFILE_CURL = 1u << 8,
    SEED0ROOT_BOOT_PROFILE_HTTPS = 1u << 9,
    SEED0ROOT_BOOT_PROFILE_APK_UPDATE = 1u << 10,
    SEED0ROOT_FD_KIND_DEVICE = 8,
    SEED0ROOT_SERVICE_DEVICE_FD = 224,
    SEED0ROOT_SERVICE_ENDPOINT_FD = 232,
    SEED0ROOT_SERVICE_READY_FD = 233,
    SEED0ROOT_SERVICE_NETD_FD = 234,
    SEED0ROOT_SERVICE_INPUT_SOURCE_FD = 235,
    SEED0ROOT_SERVICE_LOG_FD = 236,
    SEED0ROOT_SERVICE_INSTALLER_FD = 237,
};

struct seed0root_loaded_process {
    pacha_fd_t process_fd;
    uint64_t runtime_entry;
    uint64_t load_bias;
    uint64_t phdr_va;
    uint64_t phent;
    uint64_t phnum;
    uint16_t load_segments;
};

struct seed0root_started_process {
    pacha_fd_t process_fd;
    pacha_fd_t thread_fd;
    uint64_t start_ms;
};

struct seed0root_wait_result {
    uint64_t state;
    uint64_t exit_code;
    uint64_t end_ns;
    uint64_t end_cycles;
    uint64_t elapsed_ns;
    uint64_t elapsed_cycles;
};

struct seed0root_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

static int load_elf_process(
    const char *path,
    const unsigned char *image,
    uint64_t image_size,
    const struct pacha_process_fd_grant *grants,
    uint64_t grant_count,
    struct seed0root_loaded_process *out);
static int start_loaded_process(
    const struct seed0root_loaded_process *loaded,
    const char *argv0,
    pacha_fd_t bootstrap_fd,
    struct seed0root_started_process *out_started);

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] |
        ((uint32_t)p[1] << 8) |
        ((uint32_t)p[2] << 16) |
        ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const unsigned char *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr64(unsigned char *p, uint64_t value)
{
    for (unsigned i = 0; i < 8; i++) {
        p[i] = (unsigned char)(value >> (i * 8));
    }
}

static uint64_t align_down(uint64_t value)
{
    return value & ~(uint64_t)(SEED0ROOT_PAGE_SIZE - 1);
}

static uint64_t seed0root_now_ns(void)
{
    struct seed0root_timespec ts;
    memset(&ts, 0, sizeof(ts));
    const long status = pacha_syscall2(
        PACHA_RUNTIME_SYSCALL_CLOCK_GETTIME,
        PACHA_TIMERFD_CLOCK_MONOTONIC,
        (uint64_t)(uintptr_t)&ts);
    if (status != 0 || ts.tv_sec < 0 || ts.tv_nsec < 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t seed0root_read_tsc(void)
{
    uint32_t lo = 0;
    uint32_t hi = 0;
    __asm__ __volatile__("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int seed0root_starts_with(const char *text, const char *prefix)
{
    if (text == NULL || prefix == NULL) {
        return 0;
    }
    while (*prefix != '\0') {
        if (*text != *prefix) {
            return 0;
        }
        text++;
        prefix++;
    }
    return 1;
}

static int align_up(uint64_t value, uint64_t *out)
{
    if (value > UINT64_MAX - (SEED0ROOT_PAGE_SIZE - 1)) {
        return -1;
    }
    *out = (value + (SEED0ROOT_PAGE_SIZE - 1)) & ~(uint64_t)(SEED0ROOT_PAGE_SIZE - 1);
    return 0;
}

static uint64_t prot_from_elf_flags(uint32_t flags)
{
    uint64_t prot = 0;
    if ((flags & SEED0ROOT_ELF_PF_R) != 0) prot |= PACHA_PROT_READ;
    if ((flags & SEED0ROOT_ELF_PF_W) != 0) prot |= PACHA_PROT_WRITE;
    if ((flags & SEED0ROOT_ELF_PF_X) != 0) prot |= PACHA_PROT_EXEC;
    return prot;
}

static int validate_elf_header(const char *path, const unsigned char *image, uint64_t image_size)
{
    if (image == NULL || image_size < SEED0ROOT_ELF64_EHDR_BYTES) {
        return -1;
    }
    if (image[0] != 0x7f || image[1] != 'E' || image[2] != 'L' || image[3] != 'F') {
        fprintf(stderr, "[seed0root] exec: %s ELF magic invalid\n", path);
        return -2;
    }
    if (image[4] != SEED0ROOT_ELF_CLASS_64 || image[5] != SEED0ROOT_ELF_DATA_LSB ||
        image[6] != SEED0ROOT_ELF_VERSION_CURRENT) {
        fprintf(stderr, "[seed0root] exec: %s unsupported ELF ident\n", path);
        return -3;
    }
    const uint16_t e_type = rd16(image + 16);
    const uint16_t e_machine = rd16(image + 18);
    const uint32_t e_version = rd32(image + 20);
    const uint16_t e_phentsize = rd16(image + 54);
    const uint16_t e_phnum = rd16(image + 56);
    if ((e_type != SEED0ROOT_ELF_TYPE_EXEC && e_type != SEED0ROOT_ELF_TYPE_DYN) ||
        e_machine != SEED0ROOT_ELF_MACHINE_X86_64 ||
        e_version != SEED0ROOT_ELF_VERSION_CURRENT ||
        e_phentsize < SEED0ROOT_ELF64_PHDR_BYTES ||
        e_phnum == 0) {
        fprintf(stderr, "[seed0root] exec: %s unsupported ELF type=%u machine=%04x phnum=%u\n",
            path,
            e_type,
            e_machine,
            e_phnum);
        return -4;
    }
    const uint64_t e_phoff = rd64(image + 32);
    const uint64_t phdr_bytes = (uint64_t)e_phentsize * e_phnum;
    if (e_phoff > image_size || phdr_bytes > image_size - e_phoff) {
        fprintf(stderr, "[seed0root] exec: %s program headers out of range\n", path);
        return -5;
    }
    return 0;
}

static int map_elf_segment(
    const char *path,
    pacha_fd_t process_fd,
    uint64_t target_va,
    const unsigned char *image,
    uint64_t image_size,
    const unsigned char *ph,
    uint16_t index,
    uint64_t *out_mapped_va)
{
    const uint32_t p_flags = rd32(ph + 4);
    const uint64_t p_offset = rd64(ph + 8);
    const uint64_t p_vaddr = rd64(ph + 16);
    const uint64_t p_filesz = rd64(ph + 32);
    const uint64_t p_memsz = rd64(ph + 40);
    if (p_memsz < p_filesz ||
        p_offset > image_size ||
        p_filesz > image_size - p_offset ||
        (p_memsz != 0 && p_vaddr > UINT64_MAX - p_memsz)) {
        fprintf(stderr, "[seed0root] exec: %s invalid PT_LOAD[%u]\n", path, index);
        return -1;
    }
    if (p_memsz == 0) return 0;

    const uint64_t page_offset = p_vaddr - align_down(p_vaddr);
    uint64_t map_size = 0;
    if (align_up(page_offset + p_memsz, &map_size) != 0) return -2;

    const uint64_t vmo_rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE |
        PACHA_FD_RIGHT_MAP_EXEC;
    const pacha_fd_t vmo_fd = pacha_vmo_create(map_size, vmo_rights, 0);
    if (vmo_fd < 16) {
        fprintf(stderr, "[seed0root] exec: vmo_create failed segment=%u status=%ld\n", index, vmo_fd);
        return -3;
    }
    const long mmap_result = pacha_syscall6(
        PACHA_VM_SYSCALL_MMAP,
        (uint64_t)(uint32_t)vmo_fd,
        0,
        map_size,
        PACHA_PROT_READ | PACHA_PROT_WRITE,
        PACHA_MMAP_SHARED,
        0);
    unsigned char *mapped = mmap_result < 4096 ? NULL : (unsigned char *)(uintptr_t)mmap_result;
    if (mapped == NULL) {
        fprintf(stderr,
            "[seed0root] exec: mmap failed %s PT_LOAD[%u] target=0x%llx size=%llu status=%ld\n",
            path,
            index,
            (unsigned long long)target_va,
            (unsigned long long)map_size,
            mmap_result);
        (void)pacha_fd_close(vmo_fd);
        return -4;
    }
    memset(mapped, 0, (size_t)map_size);
    memcpy(mapped + page_offset, image + p_offset, (size_t)p_filesz);
    const long map_result = pacha_process_map(
        process_fd,
        vmo_fd,
        target_va,
        map_size,
        prot_from_elf_flags(p_flags),
        0);
    (void)pacha_munmap(mapped, map_size);
    (void)pacha_fd_close(vmo_fd);
    if (map_result < 4096) return -5;
    if (out_mapped_va != NULL) *out_mapped_va = (uint64_t)map_result;

    return 0;
}

static pacha_fd_t create_inherited_vmo_from_bytes_with_extra_rights(
    const void *data,
    uint64_t size,
    const char *label,
    uint64_t extra_rights)
{
    if (data == NULL || size == 0) {
        return -1;
    }
    const int trace = label != NULL && strcmp(label, "filed bootstrap fd") == 0;
    if (trace) {
        printf("[seed0root] %s create size=%llu\n", label, (unsigned long long)size);
        fflush(stdout);
    }
    uint64_t map_size = 0;
    if (align_up(size, &map_size) != 0) {
        return -2;
    }
    const uint64_t rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_SET_FLAGS |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_READ |
        PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE |
        extra_rights;
    const pacha_fd_t fd = pacha_vmo_create(map_size, rights, 0);
    if (fd < 16) {
        return -3;
    }
    if (trace) {
        printf("[seed0root] %s vmo fd=%ld map_size=%llu\n", label, fd, (unsigned long long)map_size);
        fflush(stdout);
    }
    unsigned char *mapped = pacha_mmap(fd, map_size, PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
    if (mapped == NULL) {
        (void)pacha_fd_close(fd);
        return -4;
    }
    if (trace) {
        printf("[seed0root] %s mapped\n", label);
        fflush(stdout);
    }
    memset(mapped, 0, (size_t)map_size);
    memcpy(mapped, data, (size_t)size);
    (void)pacha_munmap(mapped, map_size);
    if (trace) {
        printf("[seed0root] %s ready\n", label);
        fflush(stdout);
    }
    return fd;
}

static pacha_fd_t create_inherited_vmo_from_bytes(const void *data, uint64_t size, const char *label)
{
    return create_inherited_vmo_from_bytes_with_extra_rights(data, size, label, 0);
}

static int read_bootstrap_fd(pacha_fd_t fd, void *out, uint64_t size, const char *label)
{
    if (fd < 16 || out == NULL || size == 0) {
        return -1;
    }
    const long got = pacha_fd_read(fd, out, size);
    if (got != (long)size) {
        fprintf(stderr, "[seed0root] %s: bootstrap fd read failed fd=%ld got=%ld size=%llu\n",
            label,
            fd,
            got,
            (unsigned long long)size);
        return -2;
    }
    return 0;
}

static int find_seed0root_bootstrap_fd(char **argv, pacha_fd_t *out_fd)
{
    if (argv == NULL || out_fd == NULL) {
        return -1;
    }
    *out_fd = -1;
    char **p = argv;
    while (*p != NULL) {
        p++;
    }
    p++;
    while (*p != NULL) {
        p++;
    }
    p++;

    uint64_t bootstrap_fd = 0;
    const uint64_t *auxv = (const uint64_t *)(const void *)p;
    for (unsigned i = 0; i < 64; i++) {
        const uint64_t type = auxv[i * 2u];
        const uint64_t value = auxv[i * 2u + 1u];
        if (type == 0) {
            break;
        }
        if (type == PACHA_AT_BOOTSTRAP_FD) {
            bootstrap_fd = value;
        }
    }
    if (bootstrap_fd < 16) {
        return -2;
    }
    *out_fd = (pacha_fd_t)bootstrap_fd;
    return 0;
}

static const uint64_t seed0root_channel_rights =
    PACHA_FD_RIGHT_INSPECT |
    PACHA_FD_RIGHT_DUP |
    PACHA_FD_RIGHT_WAIT |
    PACHA_FD_RIGHT_POLL |
    PACHA_FD_RIGHT_SET_FLAGS |
    PACHA_FD_RIGHT_CLOSE |
    PACHA_FD_RIGHT_SEND |
    PACHA_FD_RIGHT_RECV |
    PACHA_FD_RIGHT_CALL |
    PACHA_FD_RIGHT_TRANSFER;

static int recv_ipc_wait(pacha_fd_t fd, struct pacha_ipc_msg *msg)
{
    if (fd < 16 || msg == NULL) {
        return -1;
    }
    return pacha_ipc_recv_wait(fd, msg, PACHA_FD_WAIT_FOREVER);
}

static void seed0root_dump_lprs_error_token(pacha_fd_t endpoint_fd, uint64_t token, const char *context);
static int seed0root_create_filed_page(pacha_fd_t *out_fd, void **out_mapped);
static void seed0root_destroy_filed_page(pacha_fd_t fd, void *mapped);
static int seed0root_create_lprs_page(pacha_fd_t *out_fd, void **out_mapped);
static void seed0root_destroy_lprs_page(pacha_fd_t fd, void *mapped);

static int seed0root_filed_page_call_fdv(
    pacha_fd_t endpoint_fd, uint32_t op, uint64_t request_id,
    const struct pacha_ipc_fd *fds, uint64_t fd_count, uint64_t word2,
    struct pacha_ipc_msg *out_reply, struct pacha_ipc_fd *reply_fds,
    uint64_t reply_fd_capacity)
{
    (void)word2;
    if (op != KB2_FILESYSTEM_OP_EXEC_PATH || !fds || !fd_count ||
        fds[0].fd < 16 || fd_count - 1 > PACHA_IPC_MAX_TRANSFER_FDS) return -22;
    filed_exec_path_t *exec = pacha_mmap((pacha_fd_t)fds[0].fd, SEED0ROOT_PAGE_SIZE,
        PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
    if (!exec) return -12;
    uint8_t *payload = NULL;
    size_t payload_size = 0;
    int status = filed_exec_payload_encode(exec, &payload, &payload_size);
    size_t path_size = exec->path ? strlen(exec->path) + 1 : 0;
    if (!status && (!path_size || payload_size > SIZE_MAX - path_size)) status = -22;
    uint8_t *tail = status ? NULL : malloc(path_size + payload_size);
    if (!status && !tail) status = -12;
    if (!status) {
        memcpy(tail, exec->path, path_size);
        memcpy(tail + path_size, payload, payload_size);
        kb2_fs_request_t request = {.opcode = op, .generation = 1,
            .sequence = request_id, .handle = exec->dir_handle, .flags = exec->flags,
            .path = {.offset = KB2_FILESYSTEM_REQUEST_SIZE, .length = path_size},
            .data = {.offset = KB2_FILESYSTEM_REQUEST_SIZE + path_size, .length = payload_size}};
        pacha_fd_t sources[PACHA_IPC_MAX_TRANSFER_FDS], replies[PACHA_IPC_MAX_TRANSFER_FDS];
        for (uint64_t i = 1; i < fd_count; ++i) sources[i - 1] = (pacha_fd_t)fds[i].fd;
        size_t count = reply_fd_capacity;
        if (count > PACHA_IPC_MAX_TRANSFER_FDS) status = -22;
        kb2_fs_response_t response;
        if (!status) status = filed_client_call(endpoint_fd, &request, tail,
            path_size + payload_size, NULL, 0, &response, sources,
            (size_t)fd_count - 1, replies, &count);
        if (!status) {
            memset(out_reply, 0, sizeof(*out_reply));
            out_reply->word1 = response.result < 0 ? (uint64_t)response.result : 0;
            out_reply->word2 = response.result < 0 ? 0 : (uint64_t)response.result;
            out_reply->fd_count = count;
            for (size_t i = 0; i < count; ++i) reply_fds[i].fd = (uint64_t)replies[i];
            if (response.result < 0) status = (int)response.result;
        }
    }
    free(tail);
    free(payload);
    (void)pacha_munmap(exec, SEED0ROOT_PAGE_SIZE);
    return status;
}

static int seed0root_filed_service_call(
    pacha_fd_t endpoint_fd, uint32_t kind, uint64_t request_id, uint32_t payload_size,
    pacha_fd_t transfer_fd, uint64_t transfer_rights, struct pacha_ipc_msg *out_reply,
    pacha_service_envelope_t *out_header)
{
    (void)payload_size;
    (void)transfer_rights;
    kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_SERVICE_BIND,
        .generation = 1, .sequence = request_id, .mode = kind};
    kb2_fs_response_t response;
    size_t count = 0;
    int status = filed_client_call(endpoint_fd, &request, NULL, 0, NULL, 0,
        &response, transfer_fd >= 16 ? &transfer_fd : NULL,
        transfer_fd >= 16 ? 1 : 0, NULL, &count);
    if (status) return status;
    if (out_reply) {
        memset(out_reply, 0, sizeof(*out_reply));
        out_reply->word1 = response.result < 0 ? (uint64_t)response.result : 0;
        out_reply->word2 = response.result < 0 ? 0 : (uint64_t)response.result;
    }
    if (out_header) {
        memset(out_header, 0, sizeof(*out_header));
        out_header->status = response.result < 0 ? response.result : 0;
        out_header->result = response.result < 0 ? 0 : (uint64_t)response.result;
    }
    return response.result < 0 ? (int)response.result : 0;
}

static int seed0root_service_call_cap(
    pacha_fd_t endpoint_fd,
    uint32_t service_id,
    uint32_t op,
    uint64_t request_id,
    pacha_fd_t page_fd,
    void *page,
    uint32_t payload_size,
    pacha_fd_t transfer_fd,
    uint64_t transfer_rights,
    struct pacha_ipc_msg *out_reply,
    pacha_fd_t *out_cap)
{
    if (out_cap) *out_cap = -1;
    if (endpoint_fd < 16 || request_id == 0 || out_reply == NULL ||
        payload_size > LPRS_PAYLOAD_BYTES)
    {
        return -1;
    }
    pacha_fd_t owned_page_fd = -1;
    void *owned_page = NULL;
    if (page_fd < 16 || page == NULL) {
        const int create_status = seed0root_create_lprs_page(&owned_page_fd, &owned_page);
        if (create_status != 0) {
            return create_status;
        }
        page_fd = owned_page_fd;
        page = owned_page;
    }

    pacha_service_envelope_t *header = (pacha_service_envelope_t *)page;
    memset(header, 0, sizeof(*header));
    header->magic = PACHA_SERVICE_REQUEST_MAGIC;
    header->header_size = sizeof(*header);
    header->service_id = service_id;
    header->op = op;
    header->flags = payload_size != 0 ? PACHA_SERVICE_FLAG_PAGE_PAYLOAD : 0;
    header->request_id = request_id;
    header->trace_id = request_id;
    header->payload_size = payload_size;
    header->fd_count = transfer_fd >= 16 ? 1u : 0u;

    struct pacha_ipc_fd fds[2];
    uint64_t fd_count = 0;
    memset(fds, 0, sizeof(fds));
    fds[fd_count].fd = (uint64_t)(uint32_t)page_fd;
    fds[fd_count].rights =
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    fd_count++;
    if (transfer_fd >= 16) {
        fds[fd_count].fd = (uint64_t)(uint32_t)transfer_fd;
        fds[fd_count].rights = transfer_rights;
        fd_count++;
    }

    const struct pacha_ipc_msg request = {
        .word0 = PACHA_SERVICE_REQUEST_MAGIC,
        .word1 = 0,
        .word2 = 0,
        .word3 = request_id,
        .fds = fds,
        .fd_count = fd_count,
    };
    struct pacha_ipc_fd cap = {0};
    memset(out_reply, 0, sizeof(*out_reply));
    out_reply->fds = &cap;
    out_reply->fd_capacity = 1;
    const int recv_status = pacha_ipc_call(endpoint_fd, &request, out_reply, PACHA_FD_WAIT_FOREVER, NULL);
    out_reply->fds = NULL;
    out_reply->fd_capacity = 0;
    if (recv_status != 0) {
        if (cap.fd >= 16) (void)pacha_fd_close((pacha_fd_t)cap.fd);
        if (owned_page_fd >= 16) {
            seed0root_destroy_lprs_page(owned_page_fd, owned_page);
        }
        return recv_status;
    }

    const pacha_service_envelope_t *reply_header =
        (const pacha_service_envelope_t *)page;
    if (out_reply->word0 != PACHA_SERVICE_REPLY_MAGIC ||
        out_reply->word3 != request_id ||
        reply_header->magic != PACHA_SERVICE_REPLY_MAGIC ||
        reply_header->header_size != sizeof(*reply_header) ||
        reply_header->service_id != service_id || reply_header->op != op ||
        reply_header->request_id != request_id ||
        reply_header->status != (int64_t)out_reply->word1 ||
        out_reply->fd_count > 1)
    {
        if (cap.fd >= 16) (void)pacha_fd_close((pacha_fd_t)cap.fd);
        if (owned_page_fd >= 16) {
            seed0root_destroy_lprs_page(owned_page_fd, owned_page);
        }
        return -2;
    }
    if ((int64_t)out_reply->word1 < 0) {
        if (cap.fd >= 16) (void)pacha_fd_close((pacha_fd_t)cap.fd);
        if (service_id == LPRS_SERVICE_ID && out_reply->word2 != 0) {
            seed0root_dump_lprs_error_token(
                endpoint_fd,
                out_reply->word2,
                "lpr supervisor call");
        }
        const int status = (int)(int64_t)out_reply->word1;
        if (owned_page_fd >= 16) {
            seed0root_destroy_lprs_page(owned_page_fd, owned_page);
        }
        return status;
    }
    if (owned_page_fd >= 16) {
        seed0root_destroy_lprs_page(owned_page_fd, owned_page);
    }
    if (out_reply->fd_count) {
        if (!out_cap || cap.fd < 16 || cap.fd >= PACHA_THREAD_SELF_FD) {
            if (cap.fd >= 16) (void)pacha_fd_close((pacha_fd_t)cap.fd);
            return -5;
        }
        *out_cap = (pacha_fd_t)cap.fd;
    }
    return 0;
}

static int seed0root_lprs_call_cap(pacha_fd_t endpoint_fd, uint32_t op,
    uint64_t request_id, pacha_fd_t page_fd, void *page, uint32_t payload_size,
    pacha_fd_t transfer_fd, struct pacha_ipc_msg *out_reply, pacha_fd_t *out_cap)
{
    const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_KILL;
    return seed0root_service_call_cap(endpoint_fd, LPRS_SERVICE_ID, op,
        request_id, page_fd, page, payload_size, transfer_fd, rights,
        out_reply, out_cap);
}

static int seed0root_lprs_call(pacha_fd_t endpoint_fd, uint32_t op, uint64_t request_id,
    pacha_fd_t page_fd, void *page, uint32_t payload_size, pacha_fd_t transfer_fd,
    struct pacha_ipc_msg *out_reply)
{
    return seed0root_lprs_call_cap(endpoint_fd, op, request_id, page_fd, page,
        payload_size, transfer_fd, out_reply, NULL);
}

static int seed0root_read_filed_text(pacha_fd_t endpoint, const char *path,
    char *output, size_t capacity)
{
    if (!output || !capacity) return -22;
    output[0] = '\0';
    kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_OPENAT2, .flags = 02000000};
    kb2_fs_response_t response;
    size_t count = 0;
    int error = filedfs_call(endpoint, &request, path, NULL, NULL, 0,
        NULL, 0, &response, NULL, 0, NULL, &count);
    if (error) return error;
    if (response.result < 0) return (int)response.result;
    uint64_t handle = response.handle;
    request = (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_PREAD,
        .handle = handle, .length = capacity - 1};
    error = filedfs_call(endpoint, &request, NULL, NULL, NULL, 0,
        output, capacity - 1, &response, NULL, 0, NULL, &count);
    if (!error && response.result < 0) error = (int)response.result;
    if (!error) output[response.data_length] = '\0';
    request = (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_CLOSE, .handle = handle};
    int closed = filedfs_call(endpoint, &request, NULL, NULL, NULL, 0,
        NULL, 0, &response, NULL, 0, NULL, &count);
    if (!closed && response.result < 0) closed = (int)response.result;
    return error ? error : closed;
}

/* Boot failures must remain inspectable when no installer TTY was opened.
 * Native stderr is serial-only; a RAM record also survives recovery to ash. */
static int seed0root_write_filed_text(pacha_fd_t endpoint, const char *path,
    const char *text)
{
    kb2_fs_request_t request = {.opcode=KB2_FILESYSTEM_OP_OPENAT2,
        .flags=O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC, .mode=0600};
    kb2_fs_response_t response;
    int status=filedfs_call(endpoint,&request,path,NULL,NULL,0,NULL,0,
        &response,NULL,0,NULL,NULL);
    if (!status && response.result<0) status=(int)response.result;
    if (status) return status;
    const uint64_t handle=response.handle;
    const size_t length=strlen(text);
    request=(kb2_fs_request_t){.opcode=KB2_FILESYSTEM_OP_PWRITE,
        .handle=handle,.length=length};
    status=filedfs_call(endpoint,&request,NULL,NULL,text,length,NULL,0,
        &response,NULL,0,NULL,NULL);
    if (!status && response.result!=(int64_t)length)
        status=response.result<0 ? (int)response.result : -5;
    request=(kb2_fs_request_t){.opcode=KB2_FILESYSTEM_OP_CLOSE,.handle=handle};
    int closed=filedfs_call(endpoint,&request,NULL,NULL,NULL,0,NULL,0,
        &response,NULL,0,NULL,NULL);
    if (!closed && response.result<0) closed=(int)response.result;
    return status ? status : closed;
}


static int seed0root_profile_has_token(const char *profile, const char *token)
{
    if (profile == NULL || token == NULL || token[0] == '\0') {
        return 0;
    }
    const size_t token_len = strlen(token);
    const char *p = profile;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',') {
            p++;
        }
        const char *start = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != ',') {
            p++;
        }
        if ((size_t)(p - start) == token_len && memcmp(start, token, token_len) == 0) {
            return 1;
        }
    }
    return 0;
}

static unsigned seed0root_boot_profile_flags(pacha_fd_t filed_endpoint_fd)
{
    unsigned flags = SEED0ROOT_DEFAULT_BOOT_PROFILE;
    char profile[128];
    const int status = seed0root_read_filed_text(
        filed_endpoint_fd,
        "/etc/pacha_boot_profile",
        profile,
        sizeof(profile));
    if (status != 0) {
        return flags;
    }
    if (seed0root_profile_has_token(profile, "all")) {
        flags |=
            SEED0ROOT_BOOT_PROFILE_MEMORY |
            SEED0ROOT_BOOT_PROFILE_BENCH |
            SEED0ROOT_BOOT_PROFILE_FS_WRITE |
            SEED0ROOT_BOOT_PROFILE_LPR;
    }
    if (seed0root_profile_has_token(profile, "memory")) {
        flags |= SEED0ROOT_BOOT_PROFILE_MEMORY;
    }
    if (seed0root_profile_has_token(profile, "bench")) {
        flags |= SEED0ROOT_BOOT_PROFILE_BENCH;
    }
    if (seed0root_profile_has_token(profile, "fs-write")) {
        flags |= SEED0ROOT_BOOT_PROFILE_FS_WRITE;
    }
    if (seed0root_profile_has_token(profile, "lpr")) {
        flags |= SEED0ROOT_BOOT_PROFILE_LPR;
    }
    if (seed0root_profile_has_token(profile, "lua")) {
        flags |= SEED0ROOT_BOOT_PROFILE_LUA;
    }
    if (seed0root_profile_has_token(profile, "dyn-needed")) {
        flags |= SEED0ROOT_BOOT_PROFILE_DYN_NEEDED;
    }
    if (seed0root_profile_has_token(profile, "chibicc")) {
        flags |= SEED0ROOT_BOOT_PROFILE_CHIBICC;
    }
    if (seed0root_profile_has_token(profile, "apk-update")) {
        flags |= SEED0ROOT_BOOT_PROFILE_APK_UPDATE;
    }
    if (seed0root_profile_has_token(profile, "curl")) {
        flags |= SEED0ROOT_BOOT_PROFILE_CURL;
    }
    if (seed0root_profile_has_token(profile, "https") ||
        seed0root_profile_has_token(profile, "curl-https")) {
        flags |= SEED0ROOT_BOOT_PROFILE_HTTPS;
    }
    printf("[seed0root] boot profile flags=%u\n", flags);
    return flags;
}

struct seed0root_live_ssh;
static void seed0root_poll_live_ssh(void *context);

static int seed0root_wait_process_with_console(pacha_fd_t process_fd, const char *label,
    struct seed0root_wait_result *out_result, struct live_console *console,
    struct seed0root_live_ssh *live_ssh)
{
    if (process_fd < 16) {
        return -1;
    }
    if (out_result != NULL) {
        memset(out_result, 0, sizeof(*out_result));
    }
    const int quiet_bench = seed0root_starts_with(label, "lpr busybox ");
    const uint64_t start_ns = seed0root_now_ns();
    const uint64_t start_cycles = seed0root_read_tsc();
    uint64_t status_words[4] = {0, 0, 0, 0};
    for (;;) {
        /* The live console owns PTY draining and GOP presentation. A child
         * that writes progress cannot update the screen while this owner is
         * asleep waiting for its exit, even though termd accepts the bytes. */
        if (live_ssh != NULL) seed0root_poll_live_ssh(live_ssh);
        if (console != NULL) {
            const int console_status = live_console_step(console);
            if (console_status != 0) return console_status;
        }
        const long wait_status = pacha_syscall2(
            PACHA_PROCESS_SYSCALL_WAIT,
            (uint64_t)(uint32_t)process_fd,
            (uint64_t)(uintptr_t)status_words);
        if (wait_status == 0) {
            const uint64_t state = status_words[0];
            const uint64_t exit_code = status_words[1];
            const uint64_t end_ns = seed0root_now_ns();
            const uint64_t elapsed_ns =
                (start_ns != 0 && end_ns >= start_ns) ? end_ns - start_ns : 0;
            const uint64_t end_cycles = seed0root_read_tsc();
            const uint64_t elapsed_cycles =
                (start_cycles != 0 && end_cycles >= start_cycles) ? end_cycles - start_cycles : 0;
            if (out_result != NULL) {
                out_result->state = state;
                out_result->exit_code = exit_code;
                out_result->end_ns = end_ns;
                out_result->end_cycles = end_cycles;
                out_result->elapsed_ns = elapsed_ns;
                out_result->elapsed_cycles = elapsed_cycles;
            }
            if (!quiet_bench) {
                printf("[seed0root] %s completed state=%llu exit=%llu ns=%llu cycles=%llu\n",
                    label != NULL ? label : "process",
                    (unsigned long long)state,
                    (unsigned long long)exit_code,
                    (unsigned long long)elapsed_ns,
                    (unsigned long long)elapsed_cycles);
            }
            if (state == SEED0ROOT_TASK_STATE_EXITED && exit_code == 0) {
                return 0;
            }
            return -5;
        }
        if (wait_status != PACHA_SYSCALL_ERR_NOT_READY &&
            wait_status != PACHA_ERR_NOT_READY)
        {
            fprintf(stderr,
                "[seed0root] %s wait failed status=%ld\n",
                label != NULL ? label : "process",
                wait_status);
            return -(int)wait_status;
        }

        struct pacha_pollfd pollfd = {
            .fd = process_fd,
            .events = PACHA_FD_EVENT_READABLE,
            .revents = 0,
        };
        (void)pacha_fd_wait_many(&pollfd, 1,
            console != NULL ? 20 : PACHA_FD_WAIT_FOREVER);
    }
}

static int seed0root_wait_process(pacha_fd_t process_fd, const char *label,
    struct seed0root_wait_result *out_result)
{
    return seed0root_wait_process_with_console(process_fd, label,
        out_result, NULL, NULL);
}

static int seed0root_create_wire_page(uint64_t size, pacha_fd_t *out_fd, void **out_mapped)
{
    if (size == 0 || out_fd == NULL || out_mapped == NULL) {
        return -1;
    }
    *out_fd = -1;
    *out_mapped = NULL;
    const uint64_t rights =
        PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    const pacha_fd_t fd = pacha_vmo_create(size, rights, 0);
    if (fd < 16) {
        fprintf(stderr,
            "[seed0root] wire page create failed bytes=%llu status=%ld\n",
            (unsigned long long)size,
            fd);
        return fd;
    }
    const long map_result = pacha_syscall6(
        PACHA_VM_SYSCALL_MMAP,
        (uint64_t)(uint32_t)fd,
        0,
        size,
        PACHA_PROT_READ | PACHA_PROT_WRITE,
        PACHA_MMAP_SHARED,
        0);
    void *mapped = map_result < 4096 ? NULL : (void *)(uintptr_t)map_result;
    if (mapped == NULL) {
        fprintf(stderr,
            "[seed0root] wire page map failed bytes=%llu status=%ld\n",
            (unsigned long long)size,
            map_result);
        (void)pacha_fd_close(fd);
        return -2;
    }
    memset(mapped, 0, (size_t)size);
    *out_fd = fd;
    *out_mapped = mapped;
    return 0;
}

static void seed0root_destroy_wire_page(uint64_t size, pacha_fd_t fd, void *mapped)
{
    if (mapped != NULL) {
        (void)pacha_munmap(mapped, size);
    }
    if (fd >= 16) {
        (void)pacha_fd_close(fd);
    }
}

static int seed0root_create_filed_page(pacha_fd_t *out_fd, void **out_mapped)
{
    return seed0root_create_wire_page(SEED0ROOT_PAGE_SIZE, out_fd, out_mapped);
}

static void seed0root_destroy_filed_page(pacha_fd_t fd, void *mapped)
{
    seed0root_destroy_wire_page(SEED0ROOT_PAGE_SIZE, fd, mapped);
}

/* Only filesystem RPC moved to a variable-sized wire VMO. The supervisor
 * still maps its complete service-ABI page, including the fixed envelope. */
static int seed0root_create_lprs_page(pacha_fd_t *out_fd, void **out_mapped)
{
    return seed0root_create_wire_page(PACHA_SERVICE_PAGE_BYTES, out_fd, out_mapped);
}

static void seed0root_destroy_lprs_page(pacha_fd_t fd, void *mapped)
{
    seed0root_destroy_wire_page(PACHA_SERVICE_PAGE_BYTES, fd, mapped);
}


static void seed0root_dump_lprs_error_token(pacha_fd_t endpoint_fd, uint64_t token, const char *context)
{
    (void)endpoint_fd;
    (void)token;
    fprintf(stderr,
        "[seed0root] lprs negative reply context=%s; detailed error trace is emitted by service\n",
        context != NULL ? context : "unknown");
}

static void seed0root_destroy_exec_page(pacha_fd_t fd, void *page)
{
    if (page) {
        filed_exec_path_t *exec = page;
        free(exec->path);
        free(exec->argv);
        free(exec->envp);
        free(exec->fd_grants);
        free(exec->strings);
    }
    seed0root_destroy_filed_page(fd, page);
}

static int seed0root_exec_init(filed_exec_path_t *exec, uint64_t argc,
    uint64_t envc, uint64_t grants, const char *path)
{
    if (!path || argc > SIZE_MAX / sizeof(*exec->argv) ||
        envc > SIZE_MAX / sizeof(*exec->envp) ||
        grants > SIZE_MAX / sizeof(*exec->fd_grants)) return -75;
    exec->argc = argc;
    exec->envc = envc;
    exec->argv = argc ? calloc((size_t)argc, sizeof(*exec->argv)) : NULL;
    exec->envp = envc ? calloc((size_t)envc, sizeof(*exec->envp)) : NULL;
    exec->fd_grants = grants ? calloc((size_t)grants, sizeof(*exec->fd_grants)) : NULL;
    size_t length = strlen(path) + 1;
    exec->path = malloc(length);
    if (!exec->path || (argc && !exec->argv) || (envc && !exec->envp) ||
        (grants && !exec->fd_grants)) return -12;
    memcpy(exec->path, path, length);
    return 0;
}

static int seed0root_exec_add_string(filed_exec_path_t *exec,
    filed_exec_string_ref_t *ref, const char *value)
{
    if (!exec || !ref || !value) return -22;
    size_t length = strlen(value) + 1;
    if (!length || exec->string_bytes > SIZE_MAX - length) return -75;
    char *strings = realloc(exec->strings, (size_t)exec->string_bytes + length);
    if (!strings) return -12;
    exec->strings = strings;
    *ref = (filed_exec_string_ref_t){.offset = exec->string_bytes, .length = length};
    memcpy(strings + exec->string_bytes, value, length);
    exec->string_bytes += length;
    return 0;
}

static int seed0root_exit_code_expected(uint64_t exit_code, const uint64_t *expected_exits, uint64_t expected_count)
{
    if (expected_exits == NULL || expected_count == 0) {
        return exit_code == 0;
    }
    for (uint64_t i = 0; i < expected_count; i++) {
        if (exit_code == expected_exits[i]) {
            return 1;
        }
    }
    return 0;
}

static int seed0root_run_exec_path_smoke_expect_any(
    pacha_fd_t filed_endpoint_fd,
    const char *path,
    const char *const *argv,
    uint64_t argc,
    const char *env,
    const char *label,
    uint64_t exec_flags,
    const uint64_t *expected_exits,
    uint64_t expected_count)
{
    if (filed_endpoint_fd < 16 || path == NULL || label == NULL ||
        argc > SIZE_MAX / sizeof(filed_exec_string_ref_t))
    {
        return -1;
    }

    pacha_fd_t page_fd = -1;
    void *page = NULL;
    int status = seed0root_create_filed_page(&page_fd, &page);
    if (status != 0) {
        return status;
    }

    filed_exec_path_t *exec = (filed_exec_path_t *)page;
    status = seed0root_exec_init(exec, argc ? argc : 1, env ? 1 : 0, 1, path);
    if (status) {
        seed0root_destroy_exec_page(page_fd, page);
        return status;
    }
    exec->dir_handle = 0;
    exec->flags = exec_flags;
    exec->argc = argc == 0 ? 1 : argc;
    exec->envc = env != NULL ? 1 : 0;
    for (uint64_t i = 0; i < exec->argc; i++) {
        const char *arg = (argc > 0 && argv != NULL && argv[i] != NULL) ? argv[i] : path;
        status = seed0root_exec_add_string(exec, &exec->argv[i], arg);
        if (status != 0) {
            seed0root_destroy_exec_page(page_fd, page);
            return status;
        }
    }
    if (env != NULL) {
        status = seed0root_exec_add_string(exec, &exec->envp[0], env);
        if (status != 0) {
            seed0root_destroy_exec_page(page_fd, page);
            return status;
        }
    }

    const uint64_t exec_start_ns = seed0root_now_ns();
    const uint64_t exec_start_cycles = seed0root_read_tsc();
    struct pacha_ipc_fd reply_fds[2];
    memset(reply_fds, 0, sizeof(reply_fds));
    struct pacha_ipc_msg reply;
    memset(&reply, 0, sizeof(reply));
    struct pacha_ipc_fd exec_fds[2] = {
        { .fd = (uint64_t)page_fd, .rights = PACHA_FD_RIGHT_CLOSE |
            PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE },
        { .fd = (uint64_t)filed_endpoint_fd,
            .rights = PACHA_LAUNCH_CLIENT | PACHA_FD_RIGHT_TRANSFER },
    };
    uint64_t exec_fd_count = 1;
    if (!(exec_flags & FILED_EXEC_LINUX_LPR)) {
        exec->flags |= FILED_EXEC_INHERIT_FDS;
        exec->inherit_fd_count = 1;
        exec->fd_grants[0].target = 240;
        exec->fd_grants[0].rights = exec_fds[1].rights;
        exec_fd_count = 2;
    }
    status = seed0root_filed_page_call_fdv(
        filed_endpoint_fd,
        KB2_FILESYSTEM_OP_EXEC_PATH,
        0x5eed0f11u,
        exec_fds,
        exec_fd_count,
        0,
        &reply,
        reply_fds,
        2);
    const uint64_t exec_reply_ns = seed0root_now_ns();
    const uint64_t exec_reply_cycles = seed0root_read_tsc();
    seed0root_destroy_exec_page(page_fd, page);
    if (status == -2) {
        return 0;
    }
    if (status != 0) {
        fprintf(stderr, "[seed0root] %s failed status=%d\n", label, status);
        return status;
    }
    if (reply.fd_count < 2 || reply_fds[0].fd < 16 || reply_fds[1].fd < 16) {
        fprintf(stderr,
            "[seed0root] %s reply invalid fd_count=%llu process_fd=%llu thread_fd=%llu\n",
            label,
            (unsigned long long)reply.fd_count,
            (unsigned long long)reply_fds[0].fd,
            (unsigned long long)reply_fds[1].fd);
        if (reply_fds[1].fd >= 16) {
            (void)pacha_fd_close((pacha_fd_t)reply_fds[1].fd);
        }
        if (reply_fds[0].fd >= 16) {
            (void)pacha_syscall2(
                PACHA_PROCESS_SYSCALL_KILL, reply_fds[0].fd, 1);
            (void)pacha_fd_close((pacha_fd_t)reply_fds[0].fd);
        }
        return -2;
    }

    const pacha_fd_t process_fd = (pacha_fd_t)reply_fds[0].fd;
    const pacha_fd_t thread_fd = (pacha_fd_t)reply_fds[1].fd;
    const int quiet_bench = seed0root_starts_with(label, "lpr busybox ");
    if (!quiet_bench) {
        printf("[seed0root] %s started process_fd=%ld thread_fd=%ld\n", label, process_fd, thread_fd);
    }

    struct seed0root_wait_result wait_result;
    status = seed0root_wait_process(process_fd, label, &wait_result);
    if (status == -5 &&
        wait_result.state == SEED0ROOT_TASK_STATE_EXITED &&
        seed0root_exit_code_expected(wait_result.exit_code, expected_exits, expected_count))
    {
        status = 0;
    }
    if (quiet_bench) {
        const uint64_t exec_end_ns = wait_result.end_ns != 0 ? wait_result.end_ns : seed0root_now_ns();
        const uint64_t exec_end_cycles = wait_result.end_cycles != 0 ? wait_result.end_cycles : seed0root_read_tsc();
        const uint64_t elapsed_ns =
            (exec_start_ns != 0 && exec_end_ns >= exec_start_ns) ? exec_end_ns - exec_start_ns : 0;
        const uint64_t reply_ns =
            (exec_start_ns != 0 && exec_reply_ns >= exec_start_ns) ? exec_reply_ns - exec_start_ns : 0;
        const uint64_t wait_ns =
            (exec_reply_ns != 0 && exec_end_ns >= exec_reply_ns) ? exec_end_ns - exec_reply_ns : 0;
        const uint64_t elapsed_cycles =
            (exec_start_cycles != 0 && exec_end_cycles >= exec_start_cycles) ? exec_end_cycles - exec_start_cycles : 0;
        const uint64_t reply_cycles =
            (exec_start_cycles != 0 && exec_reply_cycles >= exec_start_cycles) ? exec_reply_cycles - exec_start_cycles : 0;
        const uint64_t wait_cycles =
            (exec_reply_cycles != 0 && exec_end_cycles >= exec_reply_cycles) ? exec_end_cycles - exec_reply_cycles : 0;
        printf("[seed0root] %s exec_to_exit ns=%llu us=%llu exec_reply_us=%llu wait_after_reply_us=%llu cycles=%llu exec_reply_cycles=%llu wait_after_reply_cycles=%llu status=%d\n",
            label,
            (unsigned long long)elapsed_ns,
            (unsigned long long)(elapsed_ns / 1000ull),
            (unsigned long long)(reply_ns / 1000ull),
            (unsigned long long)(wait_ns / 1000ull),
            (unsigned long long)elapsed_cycles,
            (unsigned long long)reply_cycles,
            (unsigned long long)wait_cycles,
            status);
    }
    (void)pacha_fd_close(thread_fd);
    (void)pacha_fd_close(process_fd);
    return status;
}

static int seed0root_run_exec_path_smoke_expect(
    pacha_fd_t filed_endpoint_fd,
    const char *path,
    const char *const *argv,
    uint64_t argc,
    const char *env,
    const char *label,
    uint64_t exec_flags,
    uint64_t expected_exit)
{
    const uint64_t expected_exits[] = {expected_exit};
    return seed0root_run_exec_path_smoke_expect_any(
        filed_endpoint_fd,
        path,
        argv,
        argc,
        env,
        label,
        exec_flags,
        expected_exits,
        1);
}

static int seed0root_run_exec_path_smoke(
    pacha_fd_t filed_endpoint_fd,
    const char *path,
    const char *const *argv,
    uint64_t argc,
    const char *env,
    const char *label,
    uint64_t exec_flags)
{
    return seed0root_run_exec_path_smoke_expect(
        filed_endpoint_fd,
        path,
        argv,
        argc,
        env,
        label,
        exec_flags,
        0);
}

static int seed0root_run_libc_vfs_exec_smoke(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = { "/cmd/libc_vfs_exec_smoke.elf" };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/libc_vfs_exec_smoke.elf",
        argv,
        1,
        "PACHA_LIBC_VFS_EXEC_PARENT=1",
        "libc vfs exec smoke",
        0);
}

static int seed0root_run_libc_mix_bench(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = { "/cmd/libc_mix_bench.elf" };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/libc_mix_bench.elf",
        argv,
        1,
        "PACHA_LIBC_MIX_BENCH=1",
        "libc mix bench",
        0);
}

static int seed0root_run_libc_alloc_probe(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = { "/cmd/libc_alloc_probe.elf" };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/libc_alloc_probe.elf",
        argv,
        1,
        "PACHA_LIBC_ALLOC_PROBE=1",
        "libc alloc probe",
        0);
}

static int seed0root_run_lpr_minimal_smoke(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = { "/cmd/lpr_minimal_linux.elf" };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/lpr_minimal_linux.elf",
        argv,
        1,
        NULL,
        "lpr minimal smoke",
        FILED_EXEC_LINUX_LPR);
}

static int seed0root_run_lpr_ldmusl_smoke(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = {
        "/cmd/lpr_ldmusl_smoke.elf",
        "--self",
        "/cmd/lpr_ldmusl_smoke.elf",
        "--write",
        "/tmp/lpr_cli_out.txt",
    };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/lpr_ldmusl_smoke.elf",
        argv,
        5,
        "LD_LIBRARY_PATH=/lib/linux",
        "lpr ld-musl smoke",
        FILED_EXEC_LINUX_LPR);
}

static int seed0root_run_lpr_pty_probe(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = { "/cmd/lpr_pty_probe.elf" };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/lpr_pty_probe.elf",
        argv,
        1,
        "LD_LIBRARY_PATH=/lib/linux",
        "lpr pty probe",
        FILED_EXEC_LINUX_LPR);
}

static int seed0root_run_lpr_busybox_command(
    pacha_fd_t filed_endpoint_fd,
    const char *label,
    const char *const *argv,
    uint64_t argc)
{
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/alpine-busybox.elf",
        argv,
        argc,
        "LD_LIBRARY_PATH=/lib:/lib/linux",
        label,
        FILED_EXEC_LINUX_LPR);
}

static int seed0root_run_lpr_busybox_cold_echo_smoke(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = {
        "busybox",
        "echo",
        "lpr-busybox-cold-ok",
    };
    return seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox cold echo", argv, 3);
}

static int seed0root_run_lpr_busybox_dynamic_smoke(pacha_fd_t filed_endpoint_fd)
{
    const char *echo_argv[] = {
        "busybox",
        "echo",
        "lpr-busybox-dynamic-ok",
    };
    int status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox echo", echo_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *ls_argv[] = {
        "busybox",
        "ls",
        "/cmd",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox ls", ls_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *cat_argv[] = {
        "busybox",
        "cat",
        "/etc/pacha_boot_profile",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox cat", cat_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *stty_argv[] = {
        "busybox",
        "stty",
        "-F",
        "/dev/ptmx",
        "-a",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox stty ptmx", stty_argv, 5);
    if (status != 0) {
        return status;
    }

    const char *dirname_argv[] = {
        "busybox",
        "dirname",
        "/tmp/lpr-busybox-dir/file.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox dirname", dirname_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *basename_argv[] = {
        "busybox",
        "basename",
        "/tmp/lpr-busybox-dir/file.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox basename", basename_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *mkdir_argv[] = {
        "busybox",
        "mkdir",
        "/tmp/lpr-busybox-dir",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox mkdir", mkdir_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *touch_argv[] = {
        "busybox",
        "touch",
        "/tmp/lpr-busybox-dir/touched.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox touch", touch_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *touch_time_argv[] = {
        "busybox",
        "touch",
        "-t",
        "197001020304.05",
        "/tmp/lpr-busybox-dir/touched.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox touch time", touch_time_argv, 5);
    if (status != 0) {
        return status;
    }

    const char *stat_touched_argv[] = {
        "busybox",
        "stat",
        "/tmp/lpr-busybox-dir/touched.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox stat touched", stat_touched_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *chmod_argv[] = {
        "busybox",
        "chmod",
        "600",
        "/tmp/lpr-busybox-dir/touched.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox chmod", chmod_argv, 4);
    if (status != 0) {
        return status;
    }

    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox stat chmod", stat_touched_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *test_touched_argv[] = {
        "busybox",
        "test",
        "-f",
        "/tmp/lpr-busybox-dir/touched.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox test touched", test_touched_argv, 4);
    if (status != 0) {
        return status;
    }

    const char *cp_argv[] = {
        "busybox",
        "cp",
        "/etc/pacha_boot_profile",
        "/tmp/lpr-busybox-dir/copy.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox cp", cp_argv, 4);
    if (status != 0) {
        return status;
    }

    const char *test_file_argv[] = {
        "busybox",
        "test",
        "-f",
        "/tmp/lpr-busybox-dir/copy.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox test file", test_file_argv, 4);
    if (status != 0) {
        return status;
    }

    const char *mv_argv[] = {
        "busybox",
        "mv",
        "/tmp/lpr-busybox-dir/copy.txt",
        "/tmp/lpr-busybox-dir/moved.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox mv", mv_argv, 4);
    if (status != 0) {
        return status;
    }

    const char *stat_argv[] = {
        "busybox",
        "stat",
        "/tmp/lpr-busybox-dir/moved.txt",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox stat", stat_argv, 3);
    if (status != 0) {
        return status;
    }

    const char *rm_dir_argv[] = {
        "busybox",
        "rm",
        "-r",
        "/tmp/lpr-busybox-dir",
    };
    status = seed0root_run_lpr_busybox_command(filed_endpoint_fd, "lpr busybox rm dir", rm_dir_argv, 4);
    return status;
}

static int seed0root_run_lua_cli_bench(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = {
        "/cmd/lua.elf",
        "/cmd/lua_workload.lua",
    };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/lua.elf",
        argv,
        2,
        "PACHA_LUA_CLI_BENCH=1",
        "lua cli bench",
        FILED_EXEC_LINUX_LPR);
}

static int seed0root_run_lpr_dyn_needed_smoke(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = {
        "/cmd/lpr_dyn_needed.elf",
    };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/lpr_dyn_needed.elf",
        argv,
        1,
        "LD_LIBRARY_PATH=/lib:/lib/linux:/usr/lib",
        "lpr dyn needed smoke",
        FILED_EXEC_LINUX_LPR);
}

static int seed0root_run_curl_example(pacha_fd_t filed_endpoint_fd)
{
    const char *argv[] = {
        "curl",
        "-sS",
        "--connect-timeout",
        "10",
        "--max-time",
        "20",
        "http://example.com/",
    };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/curl.elf",
        argv,
        7,
        "LD_LIBRARY_PATH=/opt/curl/lib:/lib:/usr/lib",
        "curl example.com workload",
        FILED_EXEC_LINUX_LPR);
}

static void seed0root_log_curl_timing(pacha_fd_t filed_endpoint_fd, const char *path)
{
    char timing[512];
    const int status = seed0root_read_filed_text(filed_endpoint_fd, path, timing, sizeof(timing));
    if (status != 0) {
        printf("[seed0root] curl timing read failed path=%s status=%d\n", path, status);
        return;
    }
    size_t len = strlen(timing);
    if (len == 0 || timing[len - 1] != '\n') {
        if (len + 1 < sizeof(timing)) {
            timing[len++] = '\n';
            timing[len] = '\0';
        }
    }
    printf("[seed0root] curl timing %s", timing);
}

static int seed0root_run_curl_https_expected_failure(
    pacha_fd_t filed_endpoint_fd,
    const char *url,
    const char *cacert_path,
    const char *body_path,
    const char *timing_path,
    const char *timing_format,
    const char *label,
    const uint64_t *expected_exits,
    uint64_t expected_count,
    const char *connect_timeout,
    const char *max_time)
{
    const char *argv[] = {
        "curl",
        "-sS",
        "--http1.1",
        "--connect-timeout",
        connect_timeout,
        "--max-time",
        max_time,
        "--cacert",
        cacert_path,
        "--output",
        body_path,
        "--write-out",
        timing_format,
        url,
    };
    const int status = seed0root_run_exec_path_smoke_expect_any(
        filed_endpoint_fd,
        "/cmd/curl.elf",
        argv,
        14,
        "LD_LIBRARY_PATH=/opt/curl/lib:/lib:/usr/lib",
        label,
        FILED_EXEC_LINUX_LPR,
        expected_exits,
        expected_count);
    seed0root_log_curl_timing(filed_endpoint_fd, timing_path);
    return status;
}

static int seed0root_run_curl_https_example(pacha_fd_t filed_endpoint_fd)
{
    const char *head_timing_format =
        "%output{/tmp/curl-https-head.timing}"
        "curl_phase=HEAD url=%{url_effective} http=%{http_code} "
        "dns=%{time_namelookup} tcp=%{time_connect} tls=%{time_appconnect} "
        "pretransfer=%{time_pretransfer} first_byte=%{time_starttransfer} "
        "total=%{time_total} exit=%{exitcode} error=%{errormsg}\n";
    const char *get_timing_format =
        "%output{/tmp/curl-https-get.timing}"
        "curl_phase=GET url=%{url_effective} http=%{http_code} "
        "dns=%{time_namelookup} tcp=%{time_connect} tls=%{time_appconnect} "
        "pretransfer=%{time_pretransfer} first_byte=%{time_starttransfer} "
        "total=%{time_total} exit=%{exitcode} error=%{errormsg}\n";
    const char *cert_failure_timing_format =
        "%output{/tmp/curl-https-cert-failure.timing}"
        "curl_phase=CERT_FAILURE url=%{url_effective} http=%{http_code} "
        "dns=%{time_namelookup} tcp=%{time_connect} tls=%{time_appconnect} "
        "pretransfer=%{time_pretransfer} first_byte=%{time_starttransfer} "
        "total=%{time_total} exit=%{exitcode} error=%{errormsg}\n";
    const char *dns_failure_timing_format =
        "%output{/tmp/curl-https-dns-failure.timing}"
        "curl_phase=DNS_FAILURE url=%{url_effective} http=%{http_code} "
        "dns=%{time_namelookup} tcp=%{time_connect} tls=%{time_appconnect} "
        "pretransfer=%{time_pretransfer} first_byte=%{time_starttransfer} "
        "total=%{time_total} exit=%{exitcode} error=%{errormsg}\n";
    const char *timeout_timing_format =
        "%output{/tmp/curl-https-connect-timeout.timing}"
        "curl_phase=CONNECT_TIMEOUT url=%{url_effective} http=%{http_code} "
        "dns=%{time_namelookup} tcp=%{time_connect} tls=%{time_appconnect} "
        "pretransfer=%{time_pretransfer} first_byte=%{time_starttransfer} "
        "total=%{time_total} exit=%{exitcode} error=%{errormsg}\n";
    const char *head_argv[] = {
        "curl",
        "-sS",
        "--fail",
        "--http1.1",
        "-I",
        "--connect-timeout",
        "10",
        "--max-time",
        "30",
        "--cacert",
        "/etc/ssl/certs/ca-certificates.crt",
        "--output",
        "/tmp/curl-https-head.headers",
        "--write-out",
        head_timing_format,
        "https://example.com/",
    };
    int status = seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/curl.elf",
        head_argv,
        16,
        "LD_LIBRARY_PATH=/opt/curl/lib:/lib:/usr/lib",
        "curl https example.com HEAD workload",
        FILED_EXEC_LINUX_LPR);
    seed0root_log_curl_timing(filed_endpoint_fd, "/tmp/curl-https-head.timing");
    if (status != 0) {
        return status;
    }

    const char *get_argv[] = {
        "curl",
        "-sS",
        "--fail",
        "--http1.1",
        "--connect-timeout",
        "10",
        "--max-time",
        "30",
        "--cacert",
        "/etc/ssl/certs/ca-certificates.crt",
        "--output",
        "/tmp/curl-https-get.body",
        "--write-out",
        get_timing_format,
        "https://example.com/",
    };
    status = seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/curl.elf",
        get_argv,
        15,
        "LD_LIBRARY_PATH=/opt/curl/lib:/lib:/usr/lib",
        "curl https example.com GET workload",
        FILED_EXEC_LINUX_LPR);
    seed0root_log_curl_timing(filed_endpoint_fd, "/tmp/curl-https-get.timing");
    if (status != 0) {
        return status;
    }

    const uint64_t cert_failure_exits[] = {60, 77};
    status = seed0root_run_curl_https_expected_failure(
        filed_endpoint_fd,
        "https://example.com/",
        "/tmp/curl-https-get.body",
        "/tmp/curl-https-cert-failure.body",
        "/tmp/curl-https-cert-failure.timing",
        cert_failure_timing_format,
        "curl https cert failure workload",
        cert_failure_exits,
        2,
        "10",
        "30");
    if (status != 0) {
        return status;
    }

    const uint64_t dns_failure_exits[] = {6};
    status = seed0root_run_curl_https_expected_failure(
        filed_endpoint_fd,
        "https://pachaos-invalid.invalid/",
        "/etc/ssl/certs/ca-certificates.crt",
        "/tmp/curl-https-dns-failure.body",
        "/tmp/curl-https-dns-failure.timing",
        dns_failure_timing_format,
        "curl https dns failure workload",
        dns_failure_exits,
        1,
        "3",
        "6");
    if (status != 0) {
        return status;
    }

    const uint64_t timeout_exits[] = {7, 28};
    status = seed0root_run_curl_https_expected_failure(
        filed_endpoint_fd,
        "https://10.255.255.1/",
        "/etc/ssl/certs/ca-certificates.crt",
        "/tmp/curl-https-connect-timeout.body",
        "/tmp/curl-https-connect-timeout.timing",
        timeout_timing_format,
        "curl https connect timeout workload",
        timeout_exits,
        2,
        "2",
        "4");
    if (status != 0) {
        return status;
    }

    if (status == 0) {
        printf("[seed0root] curl https example.com profile completed status=0\n");
    }
    return status;
}

static int seed0root_run_chibicc_cli_bench(pacha_fd_t filed_endpoint_fd)
{
    const char *cc1_argv[] = {
        "/cmd/chibicc.elf",
        "-cc1",
        "-cc1-input",
        "/cmd/chibicc_workload.c",
        "-cc1-output",
        "/tmp/chibicc_workload.s",
        "/cmd/chibicc_workload.c",
    };
    int status = seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/chibicc.elf",
        cc1_argv,
        7,
        "PACHA_CHIBICC_CLI_BENCH=1",
        "chibicc cc1 workload",
        FILED_EXEC_LINUX_LPR);
    if (status != 0) {
        return status;
    }

    const char *as_argv[] = {
        "/usr/bin/as",
        "-o",
        "/tmp/chibicc_workload.o",
        "/tmp/chibicc_workload.s",
    };
    status = seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/usr/bin/as",
        as_argv,
        4,
        "PACHA_CHIBICC_AS_BENCH=1",
        "chibicc as workload",
        FILED_EXEC_LINUX_LPR);
    if (status != 0) {
        return status;
    }

    const char *ld_argv[] = {
        "/usr/bin/ld",
        "-static",
        "-o",
        "/tmp/chibicc_workload.elf",
        "/usr/lib/crt1.o",
        "/usr/lib/crti.o",
        "/tmp/chibicc_workload.o",
        "-L/usr/lib",
        "-lc",
        "/usr/lib/crtn.o",
    };
    status = seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/usr/bin/ld",
        ld_argv,
        10,
        "PACHA_CHIBICC_LD_BENCH=1",
        "chibicc ld workload",
        FILED_EXEC_LINUX_LPR);
    if (status != 0) {
        return status;
    }

    const char *run_argv[] = {
        "/tmp/chibicc_workload.elf",
    };
    return seed0root_run_exec_path_smoke_expect(
        filed_endpoint_fd,
        "/tmp/chibicc_workload.elf",
        run_argv,
        1,
        "PACHA_CHIBICC_RUN_BENCH=1",
        "chibicc linked workload",
        FILED_EXEC_LINUX_LPR,
        191);
}

static int seed0root_run_apk_update_smoke(pacha_fd_t filed_endpoint_fd)
{
    const char *dirs[] = {
        "/tmp/apk-update-root",
        "/tmp/apk-update-root/var",
        "/tmp/apk-update-root/var/cache",
        "/tmp/apk-update-root/var/cache/apk",
        "/tmp/apk-update-root/var/lib",
        "/tmp/apk-update-root/var/lib/apk",
        "/tmp/apk-update-root/var/log",
        "/tmp/apk-update-root/etc",
        "/tmp/apk-update-root/etc/apk",
        "/tmp/apk-update-root/lib",
        "/tmp/apk-update-root/lib/apk",
        "/tmp/apk-update-root/lib/apk/db",
    };
    for (uint64_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i += 1) {
        const char *mkdir_argv[] = {
            "busybox", "mkdir", dirs[i],
        };
        int status = seed0root_run_exec_path_smoke(
            filed_endpoint_fd,
            "/cmd/alpine-busybox.elf",
            mkdir_argv,
            3,
            "PACHA_APK_UPDATE_PREP=1",
            "apk update prep mkdir",
            FILED_EXEC_LINUX_LPR);
        if (status != 0) {
            return status;
        }
    }

    const char *resolv_cp_argv[] = {
        "busybox", "cp", "/etc/resolv.conf", "/tmp/apk-update-root/etc/resolv.conf",
    };
    int status = seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/alpine-busybox.elf",
        resolv_cp_argv,
        sizeof(resolv_cp_argv) / sizeof(resolv_cp_argv[0]),
        "PACHA_APK_UPDATE_PREP=1",
        "apk update prep resolv.conf",
        FILED_EXEC_LINUX_LPR);
    if (status != 0) {
        return status;
    }

    const char *apk_env = "LD_LIBRARY_PATH=/opt/apk-offline/lib:/lib:/lib/linux:/usr/lib";
    const char *initdb_argv[] = {
        "/cmd/apk-offline.elf",
        "--root",
        "/tmp/apk-update-root",
        "--no-network",
        "--cache-dir",
        "/tmp/apk-update-root/var/cache/apk",
        "add",
        "--initdb",
    };
    status = seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/apk-offline.elf",
        initdb_argv,
        sizeof(initdb_argv) / sizeof(initdb_argv[0]),
        apk_env,
        "apk update initdb workload",
        FILED_EXEC_LINUX_LPR);
    if (status != 0) {
        return status;
    }

    const char *apk_argv[] = {
        "/cmd/apk-offline.elf",
        "--root",
        "/tmp/apk-update-root",
        "--allow-untrusted",
        "--progress=no",
        "--logfile=no",
        "--sync=no",
        "--repository",
        "http://dl-cdn.alpinelinux.org/alpine/edge/main",
        "--cache-dir",
        "/tmp/apk-update-root/var/cache/apk",
        "update",
    };
    status = seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/apk-offline.elf",
        apk_argv,
        sizeof(apk_argv) / sizeof(apk_argv[0]),
        apk_env,
        "apk update workload",
        FILED_EXEC_LINUX_LPR);
    if (status != 0) {
        return status;
    }

    const char *apk_add_argv[] = {
        "/cmd/apk-offline.elf",
        "--root",
        "/tmp/apk-update-root",
        "--allow-untrusted",
        "--progress=no",
        "--logfile=no",
        "--sync=no",
        "--repository",
        "http://dl-cdn.alpinelinux.org/alpine/edge/main",
        "--cache-dir",
        "/tmp/apk-update-root/var/cache/apk",
        "add",
        "zlib",
    };
    status = seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/apk-offline.elf",
        apk_add_argv,
        sizeof(apk_add_argv) / sizeof(apk_add_argv[0]),
        apk_env,
        "apk add zlib workload",
        FILED_EXEC_LINUX_LPR);
    if (status != 0) {
        return status;
    }

    const char *zlib_stat_argv[] = {
        "busybox", "test", "-e", "/tmp/apk-update-root/usr/lib/libz.so.1",
    };
    return seed0root_run_exec_path_smoke(
        filed_endpoint_fd,
        "/cmd/alpine-busybox.elf",
        zlib_stat_argv,
        sizeof(zlib_stat_argv) / sizeof(zlib_stat_argv[0]),
        "PACHA_APK_ADD_VERIFY=1",
        "apk add zlib verify",
        FILED_EXEC_LINUX_LPR);
}

static int seed0root_run_storage_services(pacha_fd_t filed_endpoint_fd)
{
    int status = 0;
    if (filed_endpoint_fd >= 16) {
        printf("[seed0root] filed ready\n");
    } else {
        return -1;
    }
    const unsigned boot_profile = seed0root_boot_profile_flags(filed_endpoint_fd);
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_FS_WRITE) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_libc_vfs_exec_smoke(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_LPR) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_lpr_busybox_cold_echo_smoke(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_LPR) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_lpr_minimal_smoke(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_LPR) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_lpr_ldmusl_smoke(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_LPR) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_lpr_pty_probe(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_LPR) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_lpr_busybox_dynamic_smoke(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_MEMORY) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_libc_alloc_probe(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_BENCH) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_libc_mix_bench(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_DYN_NEEDED) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_lpr_dyn_needed_smoke(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_CURL) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_curl_example(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_HTTPS) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_curl_https_example(filed_endpoint_fd);
    }
    if ((boot_profile & (SEED0ROOT_BOOT_PROFILE_BENCH | SEED0ROOT_BOOT_PROFILE_LUA)) != 0 &&
        status == 0 &&
        filed_endpoint_fd >= 16) {
        status = seed0root_run_lua_cli_bench(filed_endpoint_fd);
    }
    if ((boot_profile & (SEED0ROOT_BOOT_PROFILE_BENCH | SEED0ROOT_BOOT_PROFILE_CHIBICC)) != 0 &&
        status == 0 &&
        filed_endpoint_fd >= 16) {
        status = seed0root_run_chibicc_cli_bench(filed_endpoint_fd);
    }
    if ((boot_profile & SEED0ROOT_BOOT_PROFILE_APK_UPDATE) != 0 && status == 0 && filed_endpoint_fd >= 16) {
        status = seed0root_run_apk_update_smoke(filed_endpoint_fd);
    }
    const unsigned sync_profile =
        boot_profile & (SEED0ROOT_BOOT_PROFILE_FS_WRITE |
                        SEED0ROOT_BOOT_PROFILE_MEMORY |
                        SEED0ROOT_BOOT_PROFILE_BENCH |
                        SEED0ROOT_BOOT_PROFILE_LPR |
                        SEED0ROOT_BOOT_PROFILE_LUA |
                        SEED0ROOT_BOOT_PROFILE_DYN_NEEDED |
                        SEED0ROOT_BOOT_PROFILE_CHIBICC |
                        SEED0ROOT_BOOT_PROFILE_APK_UPDATE |
                        SEED0ROOT_BOOT_PROFILE_CURL |
                        SEED0ROOT_BOOT_PROFILE_HTTPS);
    if (sync_profile != 0 && status == 0) {
        const uint64_t sync_start_ns = seed0root_now_ns();
        status = filed_client_sync_root(filed_endpoint_fd);
        const uint64_t sync_end_ns = seed0root_now_ns();
        const uint64_t sync_elapsed_ns =
            (sync_start_ns != 0 && sync_end_ns >= sync_start_ns) ? sync_end_ns - sync_start_ns : 0;
        printf("[seed0root] storage clean checkpoint status=%d ns=%llu us=%llu\n",
            status,
            (unsigned long long)sync_elapsed_ns,
            (unsigned long long)(sync_elapsed_ns / 1000ull));
    }
    return status;
}

static int load_elf_process(
    const char *path,
    const unsigned char *image,
    uint64_t image_size,
    const struct pacha_process_fd_grant *grants,
    uint64_t grant_count,
    struct seed0root_loaded_process *out)
{
    memset(out, 0, sizeof(*out));
    out->process_fd = -1;
    int status = validate_elf_header(path, image, image_size);
    if (status != 0) return status;

    const uint64_t e_entry = rd64(image + 24);
    const uint16_t e_type = rd16(image + 16);
    const uint64_t e_phoff = rd64(image + 32);
    const uint16_t e_phentsize = rd16(image + 54);
    const uint16_t e_phnum = rd16(image + 56);
    uint64_t load_bias = 0;
    const int use_aslr = e_type == SEED0ROOT_ELF_TYPE_DYN;
    const uint64_t process_rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_WAIT |
        PACHA_FD_RIGHT_POLL |
        PACHA_FD_RIGHT_KILL |
        PACHA_FD_RIGHT_SPAWN |
        PACHA_FD_RIGHT_MAP_INTO |
        PACHA_FD_RIGHT_SET_CONTEXT;
    const pacha_fd_t process_fd = pacha_process_create(process_rights, 0, grants, grant_count, NULL);
    if (process_fd < 16) {
        fprintf(stderr, "[seed0root] exec: process_create failed status=%ld\n", process_fd);
        return -7;
    }

    uint16_t load_count = 0;
    for (uint16_t i = 0; i < e_phnum; i++) {
        const unsigned char *ph = image + e_phoff + (uint64_t)i * e_phentsize;
        if (rd32(ph + 0) != SEED0ROOT_ELF_PT_LOAD) continue;
        const uint64_t p_vaddr = rd64(ph + 16);
        const uint64_t requested_va = (use_aslr && load_count == 0) ? PACHA_PROCESS_MAP_ANYWHERE : align_down(p_vaddr + load_bias);
        uint64_t mapped_va = 0;
        status = map_elf_segment(path, process_fd, requested_va, image, image_size, ph, i, &mapped_va);
        if (status != 0) {
            (void)pacha_fd_close(process_fd);
            return status;
        }
        if (use_aslr && load_count == 0) {
            load_bias = mapped_va - align_down(p_vaddr);
        }
        load_count++;
    }
    if (load_count == 0) {
        (void)pacha_fd_close(process_fd);
        return -6;
    }

    out->process_fd = process_fd;
    out->runtime_entry = e_entry + load_bias;
    out->load_bias = load_bias;
    out->phdr_va = load_bias + e_phoff;
    out->phent = e_phentsize;
    out->phnum = e_phnum;
    out->load_segments = load_count;
    return 0;
}

static int push_u64(unsigned char *stack, uint64_t *sp, uint64_t value)
{
    if (*sp < 8) return -1;
    *sp -= 8;
    wr64(stack + *sp, value);
    return 0;
}

static int start_loaded_process(
    const struct seed0root_loaded_process *loaded,
    const char *argv0,
    pacha_fd_t bootstrap_fd,
    struct seed0root_started_process *out_started)
{
    if (loaded == NULL || argv0 == NULL) {
        return -1;
    }
    const pacha_fd_t process_fd = loaded->process_fd;
    const uint64_t stack_rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    const pacha_fd_t stack_fd = pacha_vmo_create(PACHA_PROCESS_DEFAULT_STACK_SIZE, stack_rights, 0);
    if (stack_fd < 16) return -2;
    unsigned char *stack = pacha_mmap(
        stack_fd,
        PACHA_PROCESS_DEFAULT_STACK_SIZE,
        PACHA_PROT_READ | PACHA_PROT_WRITE,
        PACHA_MMAP_SHARED,
        0);
    if (stack == NULL) {
        (void)pacha_fd_close(stack_fd);
        return -3;
    }
    memset(stack, 0, (size_t)PACHA_PROCESS_DEFAULT_STACK_SIZE);
    const long stack_map = pacha_process_map(
        process_fd,
        stack_fd,
        PACHA_PROCESS_MAP_ANYWHERE,
        PACHA_PROCESS_DEFAULT_STACK_SIZE,
        PACHA_PROT_READ | PACHA_PROT_WRITE,
        0);
    if (stack_map < 4096) {
        (void)pacha_munmap(stack, PACHA_PROCESS_DEFAULT_STACK_SIZE);
        (void)pacha_fd_close(stack_fd);
        return -6;
    }
    const uint64_t stack_base = (uint64_t)stack_map;

    uint64_t sp = PACHA_PROCESS_DEFAULT_STACK_SIZE;
    const uint64_t argv0_len = (uint64_t)strlen(argv0) + 1;
    sp -= argv0_len;
    memcpy(stack + sp, argv0, (size_t)argv0_len);
    const uint64_t argv0_va = stack_base + sp;
    sp &= ~15ull;
    sp -= 16;
    const uint64_t random_va = stack_base + sp;
    if (pacha_getrandom(stack + sp, 16, 0) != 16) {
        (void)pacha_munmap(stack, PACHA_PROCESS_DEFAULT_STACK_SIZE);
        (void)pacha_fd_close(stack_fd);
        return -5;
    }
    sp &= ~15ull;

    if (push_u64(stack, &sp, 0) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_NULL) != 0 ||
        (bootstrap_fd >= 16 && (push_u64(stack, &sp, (uint64_t)(uint32_t)bootstrap_fd) != 0 || push_u64(stack, &sp, PACHA_AT_BOOTSTRAP_FD) != 0)) ||
        push_u64(stack, &sp, argv0_va) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_EXECFN) != 0 ||
        push_u64(stack, &sp, random_va) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_RANDOM) != 0 ||
        push_u64(stack, &sp, 0) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_SECURE) != 0 ||
        push_u64(stack, &sp, 0) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_EGID) != 0 ||
        push_u64(stack, &sp, 0) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_GID) != 0 ||
        push_u64(stack, &sp, 0) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_EUID) != 0 ||
        push_u64(stack, &sp, 0) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_UID) != 0 ||
        push_u64(stack, &sp, loaded->runtime_entry) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_ENTRY) != 0 ||
        push_u64(stack, &sp, 0) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_BASE) != 0 ||
        push_u64(stack, &sp, SEED0ROOT_PAGE_SIZE) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_PAGESZ) != 0 ||
        push_u64(stack, &sp, loaded->phnum) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_PHNUM) != 0 ||
        push_u64(stack, &sp, loaded->phent) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_PHENT) != 0 ||
        push_u64(stack, &sp, loaded->phdr_va) != 0 || push_u64(stack, &sp, SEED0ROOT_AT_PHDR) != 0 ||
        push_u64(stack, &sp, 0) != 0 ||
        push_u64(stack, &sp, 0) != 0 ||
        push_u64(stack, &sp, argv0_va) != 0 ||
        push_u64(stack, &sp, 1) != 0) {
        (void)pacha_munmap(stack, PACHA_PROCESS_DEFAULT_STACK_SIZE);
        (void)pacha_fd_close(stack_fd);
        return -5;
    }

    (void)pacha_munmap(stack, PACHA_PROCESS_DEFAULT_STACK_SIZE);
    (void)pacha_fd_close(stack_fd);

    const uint64_t thread_rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_WAIT |
        PACHA_FD_RIGHT_KILL |
        PACHA_FD_RIGHT_START |
        PACHA_FD_RIGHT_SET_CONTEXT;
    const pacha_fd_t thread_fd = pacha_thread_create(process_fd, loaded->runtime_entry, stack_base + sp, 0, 0, thread_rights);
    if (thread_fd < 16) {
        (void)pacha_fd_close(process_fd);
        return -7;
    }
    const int start_status = pacha_thread_start(thread_fd);
    if (start_status != 0) {
        (void)pacha_fd_close(thread_fd);
        (void)pacha_fd_close(process_fd);
        return -8;
    }
    if (out_started != NULL) {
        out_started->process_fd = process_fd;
        out_started->thread_fd = thread_fd;
    } else {
        (void)pacha_fd_close(thread_fd);
        (void)pacha_fd_close(process_fd);
    }
    return 0;
}

static int prepare_filed_storage_bootstrap(
    const storage_seed0root_bootstrap_t *bootstrap,
    pacha_fd_t filed_endpoint_fd,
    storage_filed_bootstrap_t *out_bootstrap)
{
    if (bootstrap == NULL ||
        out_bootstrap == NULL ||
        filed_endpoint_fd < 16 ||
        bootstrap->bootfs_fd < 16 || bootstrap->bootfs_size < 104 ||
        !storage_root_uuid_valid(bootstrap->root_partuuid) ||
        !storage_root_uuid_valid(bootstrap->root_uuid) ||
        !storage_root_fstype_valid(bootstrap->root_fstype))
    {
        return -1;
    }

    memset(out_bootstrap, 0, sizeof(*out_bootstrap));
    out_bootstrap->magic = STORAGE_FILED_BOOTSTRAP_MAGIC;
    out_bootstrap->device_fd = bootstrap->device_fd;
    out_bootstrap->control_fd = (uint64_t)(uint32_t)filed_endpoint_fd;
    out_bootstrap->bootfs_fd = bootstrap->bootfs_fd;
    out_bootstrap->bootfs_size = bootstrap->bootfs_size;
    memcpy(out_bootstrap->root_partuuid, bootstrap->root_partuuid, 16);
    memcpy(out_bootstrap->root_uuid, bootstrap->root_uuid, 16);
    memcpy(out_bootstrap->root_fstype, bootstrap->root_fstype, sizeof(out_bootstrap->root_fstype));
    out_bootstrap->sandbox_ram_bytes = bootstrap->sandbox_ram_bytes;
    out_bootstrap->queue_size = bootstrap->queue_size;
    out_bootstrap->queue_arena_bytes = bootstrap->queue_arena_bytes;

    return 0;
}

#include <pacha/acpi_pci.h>

struct seed0root_root_devices {
    pacha_fd_t gpu_netd_endpoint;
    struct pacha_ipc_channel_pair display_ready;
    pacha_fd_t acpi_pci_fd;
    size_t acpi_pci_bytes;
    pacha_fd_t acpi_tables_fd;
    size_t acpi_tables_bytes;
    struct {
        uint64_t device_count;
        struct pacha_root_device_record *devices;
    } metadata;
    pacha_fd_t *fds;
};

struct seed0root_live_usb_ready {
    pacha_fd_t *fds;
    struct seed0root_installer_source {
        pacha_fd_t fd;
        uint32_t kind;
        uint64_t resource_id;
    } *installer_sources;
    size_t count;
    size_t installer_count;
    size_t usb_count;
    size_t capacity;
    pacha_fd_t net_fd;
    int net_state; /* 0 absent, 1 pending, 2 ready, 3 failed */
    int net_ipv4_ready;
    int net_status;
    uint64_t net_stage;
    unsigned net_carrier, net_mtu;
    unsigned net_nic_step, net_loaded, net_pci_bound;
    int net_detail;
    uint64_t net_source;
    unsigned net_line;
    unsigned net_fault_vector, net_fault_error_code, net_fault_core_relative;
    uint64_t net_fault_ip, net_fault_address;
};

static void seed0root_record_installer_boot(pacha_fd_t filed_fd,
    const char *stage, int marker_status, int enabled, int status, uint64_t result,
    const struct seed0root_live_usb_ready *devices)
{
    size_t pending=0, failed=0;
    for (size_t i=0; i<devices->count; ++i) {
        pending+=devices->fds[i]>=16;
        failed+=devices->fds[i]==-2;
    }
    char text[512];
    (void)snprintf(text,sizeof(text),
        "stage=%s\nmarker_read_status=%d\ninstaller_enabled=%d\nstatus=%d\n"
        "ui_result=%llu\nusb_controllers=%zu\nsource_count=%zu\n"
        "pending=%zu\nfailed=%zu\n",
        stage,marker_status,enabled,status,(unsigned long long)result,
        devices->usb_count,devices->installer_count,pending,failed);
    int logged=seed0root_write_filed_text(filed_fd,
        "/run/pacha/installer-boot-status",text);
    if (logged) fprintf(stderr,"[seed0root] installer boot status write failed=%d\n",logged);
}

static int seed0root_prepare_usb_ready(struct seed0root_live_usb_ready *ready,
    size_t device_count)
{
    ready->net_fd = -1;
    if (!device_count) return 0;
    ready->fds = calloc(device_count, sizeof(*ready->fds));
    ready->installer_sources = calloc(device_count, sizeof(*ready->installer_sources));
    if (!ready->fds || !ready->installer_sources) {
        free(ready->fds); free(ready->installer_sources);
        ready->fds = NULL; ready->installer_sources = NULL;
        return -12;
    }
    ready->capacity = device_count;
    return 0;
}

static void seed0root_close_live_usb_ready(struct seed0root_live_usb_ready *ready)
{
    if (ready == NULL) return;
    for (size_t i = 0; i < ready->count; i++)
        if (ready->fds[i] >= 16) (void)pacha_fd_close(ready->fds[i]);
    for (size_t i = 0; i < ready->installer_count; i++)
        if (ready->installer_sources[i].fd >= 16)
            (void)pacha_fd_close(ready->installer_sources[i].fd);
    if (ready->net_fd >= 16) (void)pacha_fd_close(ready->net_fd);
    free(ready->fds);
    free(ready->installer_sources);
    memset(ready, 0, sizeof(*ready));
}

static void seed0root_poll_live_usb_ready(void *context)
{
    struct seed0root_live_usb_ready *ready = context;
    if (ready == NULL) return;
    for (size_t i = 0; i < ready->count; i++) {
        const pacha_fd_t fd = ready->fds[i];
        if (fd < 16) continue;
        struct pacha_pollfd event = {
            .fd = fd,
            .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP,
        };
        const long polled = pacha_fd_wait_many(&event, 1, 0);
        if (polled == PACHA_ERR_NOT_READY) continue;
        struct pacha_ipc_msg message = {0};
        const int received = polled == 1 &&
            (event.revents & PACHA_FD_EVENT_READABLE) != 0 ?
            pacha_ipc_recv(fd, &message) : -5;
        const int healthy = received == 0 &&
            message.word0 == USBD_BOOT_READY_MAGIC && message.word1 == 0 &&
            message.word2 == 1 && message.fd_count == 0;
        printf("[seed0root] %s slot %zu %s receive=%d service=%lld\n",
            i < ready->usb_count ? "usbd" : "nvmed",
            i < ready->usb_count ? i : i - ready->usb_count,
            healthy ? "ready" : "failed", received,
            (long long)message.word1);
        fflush(stdout);
        (void)pacha_fd_close(fd);
        /* Keep the first readiness result for the boot report without
         * waiting for slow real USB hubs before launching ash. */
        ready->fds[i] = healthy ? -1 : -2;
    }
    if (ready->net_fd >= 16) {
        struct pacha_pollfd event = {.fd = ready->net_fd,
            .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP};
        const long polled = pacha_fd_wait_many(&event, 1, 0);
        if (polled != PACHA_ERR_NOT_READY) {
            struct pacha_ipc_msg message = {0};
            const int received = polled == 1 &&
                (event.revents & PACHA_FD_EVENT_READABLE) != 0 ?
                pacha_ipc_recv(ready->net_fd, &message) : -5;
            const int fault_report = message.word0 == NETD_BOOT_FAULT_MAGIC;
            if (received == 0 && message.fd_count == 0 &&
                (fault_report || (message.word0 == NETD_BOOT_STATUS_MAGIC &&
                (message.word2 & 0xffu) >= NETD_BOOT_STAGE_NIC &&
                (message.word2 & 0xffu) <= NETD_BOOT_STAGE_LINK))) {
                ready->net_status = (int)(int32_t)message.word1;
                ready->net_stage = fault_report ? NETD_BOOT_STAGE_FAULT :
                    message.word2 & 0xffu;
                if (!fault_report && ready->net_status == 0 &&
                    ready->net_stage == NETD_BOOT_STAGE_IPV4)
                    ready->net_ipv4_ready = 1;
                if (fault_report) {
                    const unsigned encoded = (unsigned)(message.word1 >> 32);
                    ready->net_fault_error_code = encoded & 0xffffu;
                    ready->net_fault_vector = (encoded >> 16) & 0x7fffu;
                    ready->net_fault_core_relative = encoded >> 31;
                    ready->net_fault_ip = message.word2;
                    ready->net_fault_address = message.word3;
                } else if (ready->net_status && ready->net_stage == NETD_BOOT_STAGE_NIC) {
                    ready->net_nic_step = (unsigned)((message.word2 >> 8) & 0xffu);
                    ready->net_loaded = (unsigned)((message.word2 >> 16) & 0xffu);
                    ready->net_pci_bound = (unsigned)((message.word2 >> 24) & 1u);
                    ready->net_line = (unsigned)(message.word2 >> 32);
                    ready->net_detail = (int)(int32_t)(message.word1 >> 32);
                    ready->net_source = message.word3;
                } else if (!ready->net_status) {
                    ready->net_carrier = (unsigned)(message.word3 & 0xffu);
                    ready->net_mtu = (unsigned)(message.word3 >> 8);
                }
                ready->net_state = ready->net_status ? 3 : 2;
            } else {
                ready->net_state = 3;
                ready->net_status = received ? received : -22;
                ready->net_stage = 0;
            }
            printf("[seed0root] netd state=%d stage=%llu status=%d nic_step=%u detail=%d loaded=%u pci_bound=%u source=0x%llx line=%u carrier=%u mtu=%u fault_vector=%u fault_code=%u fault_core=%u fault_ip=0x%llx fault_addr=0x%llx\n",
                ready->net_state, (unsigned long long)ready->net_stage,
                ready->net_status, ready->net_nic_step, ready->net_detail,
                ready->net_loaded, ready->net_pci_bound,
                (unsigned long long)ready->net_source, ready->net_line,
                ready->net_carrier, ready->net_mtu,
                ready->net_fault_vector, ready->net_fault_error_code,
                ready->net_fault_core_relative,
                (unsigned long long)ready->net_fault_ip,
                (unsigned long long)ready->net_fault_address);
            fflush(stdout);
            if (ready->net_state == 3) {
                (void)pacha_fd_close(ready->net_fd);
                ready->net_fd = -1;
            }
        }
    }
}

static void seed0root_close_root_devices(struct seed0root_root_devices *devices)
{
    if (devices == NULL) return;
    if (devices->gpu_netd_endpoint >= 16) (void)pacha_fd_close(devices->gpu_netd_endpoint);
    if (devices->display_ready.a >= 16) (void)pacha_fd_close(devices->display_ready.a);
    if (devices->display_ready.b >= 16) (void)pacha_fd_close(devices->display_ready.b);
    if (devices->acpi_pci_fd >= 16) (void)pacha_fd_close(devices->acpi_pci_fd);
    if (devices->acpi_tables_fd >= 16) (void)pacha_fd_close(devices->acpi_tables_fd);
    for (uint64_t i = 0; i < devices->metadata.device_count; i++)
        if (devices->fds[i] >= 16) (void)pacha_fd_close(devices->fds[i]);
    free(devices->fds);
    free(devices->metadata.devices);
    memset(devices, 0, sizeof(*devices));
}

static pacha_fd_t storage_pressure_export = -1;
static pacha_fd_t pressure_manager_export = -1;
static int seed0root_register_pressure(pacha_fd_t manager_fd) {
    if (storage_pressure_export < 16) return -22;
    struct pacha_ipc_fd fds[PACHA_IPC_MAX_TRANSFER_FDS] = {0};
    struct pacha_ipc_msg message = {.fds=fds, .fd_capacity=PACHA_IPC_MAX_TRANSFER_FDS};
    int status = pacha_ipc_recv_wait(storage_pressure_export, &message, 120000);
    if (!status && (message.word0 != PACHA_PRESSURE_REGISTER || !message.word1 ||
        message.word2 || message.word3 || message.fd_count != 2)) status = -22;
    uint64_t watch = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_CLOSE;
    if (!status) {
        for (unsigned i=0; i<2; ++i) {
            struct pacha_fd_info info = {0};
            uint64_t rights = i ? watch : PACHA_PRESSURE_RIGHTS;
            if (pacha_fd_get_info(fds[i].fd, &info) ||
                info.kind != (i ? PACHA_FD_KIND_PROCESS : PACHA_FD_KIND_CHANNEL) ||
                (info.rights & (rights|PACHA_FD_RIGHT_TRANSFER)) != (rights|PACHA_FD_RIGHT_TRANSFER)) {
                status = -13; break;
            }
            fds[i].rights = rights;
            fds[i].flags = PACHA_FD_FLAG_CLOEXEC;
            fds[i].transfer_flags = 0;
        }
    }
    uint64_t received = message.fd_count;
    if (!status) {
        fds[2] = (struct pacha_ipc_fd){.fd=storage_pressure_export, .rights=watch,
            .flags=PACHA_FD_FLAG_CLOEXEC};
        message.fd_count = 3;
        status = pacha_ipc_send(manager_fd, &message);
    }
    for (uint64_t i=0; i<received; ++i) if (fds[i].fd>=16) (void)pacha_fd_close(fds[i].fd);
    (void)pacha_fd_close(storage_pressure_export); storage_pressure_export = -1;
    printf("[seed0root] pressure registration status=%d\n", status);
    return status;
}

static int seed0root_receive_root_handoff(
    pacha_fd_t channel_fd,
    struct seed0root_root_devices *out)
{
    if (channel_fd < 16 || out == NULL) return -22;
    memset(out, 0, sizeof(*out));
    int status = 0;
    for (;;) {
        struct pacha_ipc_fd fds[1 + PACHA_ROOT_HANDOFF_BATCH_DEVICES];
        memset(fds, 0, sizeof(fds));
        struct pacha_ipc_msg msg;
        memset(&msg, 0, sizeof(msg));
        msg.fds = fds;
        msg.fd_capacity = 1 + PACHA_ROOT_HANDOFF_BATCH_DEVICES;
        status = recv_ipc_wait(channel_fd, &msg);
        if (!status && (msg.word0 == PACHA_ROOT_ACPI_TABLES || msg.word0 == PACHA_ROOT_ACPI_PCI)) {
            int pci = msg.word0 == PACHA_ROOT_ACPI_PCI;
            pacha_fd_t *slot = pci ? &out->acpi_pci_fd : &out->acpi_tables_fd;
            size_t *bytes = pci ? &out->acpi_pci_bytes : &out->acpi_tables_bytes;
            struct pacha_fd_info tables;
            const uint64_t rights = PACHA_FD_RIGHT_INSPECT | (pci ? 0 : PACHA_FD_RIGHT_READ) |
                PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER;
            if (*slot || (pci && msg.word1 % sizeof(struct pacha_acpi_pci_record)) || !msg.word1 || msg.word2 || msg.word3 ||
                msg.fd_count != 1 || fds[0].fd < 16 ||
                pacha_fd_get_info((pacha_fd_t)fds[0].fd, &tables) ||
                tables.kind != PACHA_FD_KIND_VMO || tables.rights != rights ||
                msg.word1 > tables.size || tables.size - msg.word1 >= 4096) {
                status = -22;
                goto fail_batch;
            }
            *slot = (pacha_fd_t)fds[0].fd;
            *bytes = msg.word1;
            continue;
        }
        if (status != 0 || msg.word0 != PACHA_ROOT_HANDOFF_MAGIC ||
            msg.word1 != sizeof(struct pacha_root_handoff) ||
            msg.word2 > PACHA_ROOT_HANDOFF_BATCH_DEVICES ||
            msg.fd_count != msg.word2 + 1 || fds[0].fd < 16 ||
            (msg.word3 & ~PACHA_ROOT_HANDOFF_FLAG_LAST) != 0) {
            if (status == 0) status = -22;
            goto fail_batch;
        }

        struct pacha_fd_info info;
        memset(&info, 0, sizeof(info));
        if (pacha_fd_get_info((pacha_fd_t)fds[0].fd, &info) != 0 ||
            info.kind != PACHA_FD_KIND_VMO ||
            (info.rights & PACHA_FD_RIGHT_MAP_READ) == 0) {
            status = -13;
            goto fail_batch;
        }
        const void *page = pacha_mmap((pacha_fd_t)fds[0].fd, 4096, PACHA_PROT_READ,
            PACHA_MMAP_SHARED, 0);
        if (page == NULL) {
            status = -5;
            goto fail_batch;
        }
        struct pacha_root_handoff batch;
        memcpy(&batch, page, sizeof(batch));
        (void)pacha_munmap((void *)page, 4096);
        if (batch.magic != PACHA_ROOT_HANDOFF_MAGIC ||
            batch.size != sizeof(batch) ||
            batch.device_count != msg.word2 || batch.flags != msg.word3) {
            status = -22;
            goto fail_batch;
        }
        uint32_t seen = 0;
        for (uint64_t i = 0; i < batch.device_count; i++) {
            const struct pacha_root_device_record *record = &batch.devices[i];
            if (record->transfer_index >= batch.device_count ||
                (seen & (1u << record->transfer_index)) != 0) {
                status = -22;
                goto fail_batch;
            }
            seen |= 1u << record->transfer_index;
            const pacha_fd_t fd = (pacha_fd_t)fds[1 + record->transfer_index].fd;
            memset(&info, 0, sizeof(info));
            if (fd < 16 || pacha_fd_get_info(fd, &info) != 0 ||
                info.kind != (record->resource_kind == PACHA_ROOT_DEVICE_PLATFORM ?
                    PACHA_FD_KIND_PLATFORM_DEVICE : SEED0ROOT_FD_KIND_DEVICE) ||
                (info.rights & (PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE)) !=
                    (PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE)) {
                status = -13;
                goto fail_batch;
            }
        }
        for (uint64_t i = 0; i < batch.device_count; i++) {
            const struct pacha_root_device_record *record = &batch.devices[i];
            const pacha_fd_t fd = (pacha_fd_t)fds[1 + record->transfer_index].fd;
            struct pacha_capsule_info capsule;
            if ((record->resource_kind != PACHA_ROOT_DEVICE_PCI &&
                    record->resource_kind != PACHA_ROOT_DEVICE_PLATFORM) ||
                pacha_capsule_query(fd, &capsule) || capsule.device != record->resource_id ||
                (record->resource_kind == PACHA_ROOT_DEVICE_PLATFORM &&
                    (capsule.kind != PACHA_CAPSULE_KIND_PLATFORM_DEVICE ||
                     capsule.index != record->platform_kind || record->vendor_id ||
                     record->device_id || record->subsystem_id || record->class_code ||
                     record->pci_segment || record->pci_bus || record->pci_device || record->pci_function)) ||
                (record->resource_kind == PACHA_ROOT_DEVICE_PCI &&
                    (capsule.kind != PACHA_CAPSULE_KIND_DEVICE || record->platform_kind))) {
                status = -13; goto fail_batch;
            }
        }
        if (batch.device_count > (SIZE_MAX / sizeof(*out->fds)) -
                out->metadata.device_count ||
            batch.device_count > (SIZE_MAX / sizeof(*out->metadata.devices)) -
                out->metadata.device_count) {
            status = -7;
            goto fail_batch;
        }
        const size_t total = (size_t)(out->metadata.device_count + batch.device_count);
        if (total != 0) {
            struct pacha_root_device_record *records =
                realloc(out->metadata.devices, total * sizeof(*records));
            if (records == NULL) {
                status = -3;
                goto fail_batch;
            }
            out->metadata.devices = records;
            pacha_fd_t *more_fds = realloc(out->fds, total * sizeof(*more_fds));
            if (more_fds == NULL) {
                status = -3;
                goto fail_batch;
            }
            out->fds = more_fds;
        }
        for (uint64_t i = 0; i < batch.device_count; i++) {
            const size_t slot = (size_t)out->metadata.device_count + (size_t)i;
            out->metadata.devices[slot] = batch.devices[i];
            out->fds[slot] = (pacha_fd_t)fds[1 + batch.devices[i].transfer_index].fd;
            fds[1 + batch.devices[i].transfer_index].fd = 0;
        }
        out->metadata.device_count += batch.device_count;
        (void)pacha_fd_close((pacha_fd_t)fds[0].fd);
        fds[0].fd = 0;
        if ((batch.flags & PACHA_ROOT_HANDOFF_FLAG_LAST) != 0) break;
        continue;

fail_batch:
        for (uint64_t i = 0; i < 1 + PACHA_ROOT_HANDOFF_BATCH_DEVICES; i++)
            if (fds[i].fd >= 16) (void)pacha_fd_close((pacha_fd_t)fds[i].fd);
        (void)pacha_fd_close(channel_fd);
        seed0root_close_root_devices(out);
        fprintf(stderr, "[seed0root] invalid root capability handoff status=%d\n", status);
        return status;
    }
    status = seed0root_register_pressure(channel_fd);
    if (!status) pressure_manager_export = channel_fd;
    else (void)pacha_fd_close(channel_fd);
    if (status) { seed0root_close_root_devices(out); return status; }
    printf("[seed0root] root capability handoff received devices=%llu\n",
        (unsigned long long)out->metadata.device_count);
    fflush(stdout);
    return 0;
}

static int seed0root_find_root_device(
    const struct seed0root_root_devices *devices,
    uint64_t vendor_id,
    uint64_t device_id,
    uint64_t alternate_device_id)
{
    if (devices == NULL) return -1;
    for (uint64_t i = 0; i < devices->metadata.device_count; i++) {
        const struct pacha_root_device_record *record = &devices->metadata.devices[i];
        if (record->vendor_id == vendor_id &&
            (record->device_id == device_id || record->device_id == alternate_device_id))
            return (int)i;
    }
    return -1;
}

static int seed0root_find_root_network(const struct seed0root_root_devices *devices)
{
    if (devices == NULL) return -1;
    for (uint64_t i = 0; i < devices->metadata.device_count; ++i)
        if ((devices->metadata.devices[i].class_code >> 8) == 0x0200)
            return (int)i;
    /* The Wi-Fi closure is deliberately scoped to the validated AX210 PCI
     * identity. Do not claim unrelated wireless devices at boot merely
     * because their class is network-other. The driver remains userland. */
    for (uint64_t i = 0; i < devices->metadata.device_count; ++i) {
        const struct pacha_root_device_record *record = &devices->metadata.devices[i];
        if (record->class_code == 0x028000 && record->vendor_id == 0x8086 &&
            record->device_id == 0x2725) return (int)i;
    }
    return -1;
}

static int seed0root_parse_hex_sha_line(const char *text, const char *key,
    uint8_t digest[32], const char **next)
{
    const size_t key_length = strlen(key);
    if (strncmp(text, key, key_length))
        return -22;
    const char *hex = text + key_length;
    for (unsigned i = 0; i < 32; i++) {
        unsigned value = 0;
        for (unsigned j = 0; j < 2; j++) {
            const char c = hex[i * 2 + j];
            const unsigned digit = c >= '0' && c <= '9' ? (unsigned)(c - '0') :
                c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : 16;
            if (digit == 16)
                return -22;
            value = value * 16 + digit;
        }
        digest[i] = (uint8_t)value;
    }
    if (hex[64] != '\n')
        return -22;
    *next = hex + 65;
    return 0;
}

static int seed0root_parse_gpu_probe_policy(const char *text,
    struct gpud_boot_config *config)
{
    static const char root_key[] = "package_root=";
    if (!text || !config || strncmp(text, root_key, sizeof(root_key) - 1))
        return -22;
    const char *root = text + sizeof(root_key) - 1;
    const char *newline = strchr(root, '\n');
    if (!newline || newline == root ||
        (size_t)(newline - root) >= sizeof(config->package_root))
        return -22;
    memcpy(config->package_root, root, (size_t)(newline - root));
    config->package_root[newline - root] = 0;
    const char *next = newline + 1;
    if (seed0root_parse_hex_sha_line(next, "firmware_sha256=",
            config->firmware_sha256, &next) ||
        seed0root_parse_hex_sha_line(next, "manifest_sha256=",
            config->manifest_sha256, &next) ||
        seed0root_parse_hex_sha_line(next, "sandbox_sha256=",
            config->sandbox_sha256, &next) || *next)
        return -22;
    return 0;
}

#if defined(SEED0ROOT_UNIXD_CONTRACT_TEST) && SEED0ROOT_UNIXD_CONTRACT_TEST
/* Test builds retain only the capability returned for this exact launch.
 * No PID lookup, new kernel authority, or service control API is needed. */
static pacha_fd_t seed0root_test_netd_process = -1;
static int seed0root_test_native_status;
#endif

static int seed0root_exec_native_service_args(
    pacha_fd_t filed_endpoint_fd,
    const char *path,
    const void *bootstrap,
    uint64_t bootstrap_size,
    const struct pacha_process_fd_grant *grants,
    uint64_t inherit_count,
    uint64_t request_id,
    const char *const *argv, uint64_t argc, const char *env,
    pacha_fd_t *out_process)
{
    if (out_process) *out_process = -1;
    if (filed_endpoint_fd < 16 || path == NULL || bootstrap == NULL ||
        bootstrap_size == 0 || inherit_count > SEED0ROOT_NATIVE_MAX_TRANSFER_FDS ||
        (inherit_count && grants == NULL) || !argc || !argv)
        return -22;
    const pacha_fd_t bootstrap_fd = create_inherited_vmo_from_bytes(
        bootstrap, bootstrap_size, "service bootstrap fd");
    if (bootstrap_fd < 16) return bootstrap_fd;

    pacha_fd_t page_fd = -1;
    void *page = NULL;
    int status = seed0root_create_filed_page(&page_fd, &page);
    if (status != 0) {
        (void)pacha_fd_close(bootstrap_fd);
        return status;
    }
    filed_exec_path_t *exec = (filed_exec_path_t *)page;
    status = seed0root_exec_init(exec, argc, env ? 1 : 0, inherit_count, path);
    if (status) {
        seed0root_destroy_exec_page(page_fd, page);
        (void)pacha_fd_close(bootstrap_fd);
        return status;
    }
    exec->flags = FILED_EXEC_BOOTSTRAP_FD | FILED_EXEC_INHERIT_FDS;
    exec->inherit_fd_count = inherit_count;
    for (uint64_t i = 0; !status && i < argc; ++i)
        status = seed0root_exec_add_string(exec, &exec->argv[i], argv[i]);
    if (!status && env) status = seed0root_exec_add_string(exec, &exec->envp[0], env);
    for (uint64_t i = 0; status == 0 && i < inherit_count; i++) {
        if (grants[i].source_fd < 16 || grants[i].target_fd < 16 ||
            grants[i].target_fd >= PACHA_THREAD_SELF_FD)
            status = -22;
        exec->fd_grants[i] = (filed_exec_fd_grant_t){ .target = grants[i].target_fd,
            .rights = grants[i].rights, .flags = grants[i].flags };
    }
    struct pacha_ipc_fd fds[2 + SEED0ROOT_NATIVE_MAX_TRANSFER_FDS];
    memset(fds, 0, sizeof(fds));
    fds[0].fd = (uint64_t)(uint32_t)page_fd;
    fds[0].rights = PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    for (uint64_t i = 0; status == 0 && i < inherit_count; i++) {
        fds[1 + i].fd = grants[i].source_fd;
        fds[1 + i].rights = grants[i].rights | PACHA_FD_RIGHT_TRANSFER;
    }
    fds[1 + inherit_count].fd = (uint64_t)(uint32_t)bootstrap_fd;
    fds[1 + inherit_count].rights = PACHA_LAUNCH_BLOB | PACHA_FD_RIGHT_TRANSFER;

    struct pacha_ipc_fd reply_fds[2];
    memset(reply_fds, 0, sizeof(reply_fds));
    struct pacha_ipc_msg reply;
    if (status == 0)
        status = seed0root_filed_page_call_fdv(filed_endpoint_fd,
            KB2_FILESYSTEM_OP_EXEC_PATH, request_id, fds, inherit_count + 2, 0,
            &reply, reply_fds, 2);
    seed0root_destroy_exec_page(page_fd, page);
    (void)pacha_fd_close(bootstrap_fd);
    if (status == 0 && reply.fd_count < 2) status = -5;
    if (!status && out_process) {
        *out_process = (pacha_fd_t)reply_fds[0].fd;
        reply_fds[0].fd = 0;
    }
#if defined(SEED0ROOT_UNIXD_CONTRACT_TEST) && SEED0ROOT_UNIXD_CONTRACT_TEST
    if (status == 0 && strcmp(path, "/srv/netd.elf") == 0) {
        seed0root_test_netd_process = (pacha_fd_t)reply_fds[0].fd;
        reply_fds[0].fd = 0;
    }
#endif
    for (uint64_t i = 0; i < 2; i++)
        if (reply_fds[i].fd >= 16) (void)pacha_fd_close((pacha_fd_t)reply_fds[i].fd);
    return status;
}

static int seed0root_exec_native_service(pacha_fd_t filed_endpoint_fd, const char *path,
    const void *bootstrap, uint64_t bootstrap_size,
    const struct pacha_process_fd_grant *grants, uint64_t inherit_count,
    uint64_t request_id)
{
    const char *argv[] = {path};
    return seed0root_exec_native_service_args(filed_endpoint_fd, path,
        bootstrap, bootstrap_size, grants, inherit_count, request_id,
        argv, 1, NULL, NULL);
}

static int seed0root_filed_cutover_smoke(pacha_fd_t filed_endpoint_fd)
{
    char profile[128];
    if (seed0root_read_filed_text(filed_endpoint_fd, "/etc/pacha_boot_profile",
            profile, sizeof(profile)) ||
        !seed0root_profile_has_token(profile, "fs-storage-cutover")) return 0;
    /* Only an explicitly staged test profile launches this fixture. Keep the
     * normal service bootstrap/grant path, not a second native ELF loader. */
    const filed_smoke_bootstrap_t bootstrap = {
        .magic = FILED_SMOKE_BOOTSTRAP_MAGIC, .public_endpoint_fd = 240};
    const struct pacha_process_fd_grant grants[] = {
        PACHA_LAUNCH_GRANT(filed_endpoint_fd, 240, PACHA_LAUNCH_CLIENT)};
    const char *argv[] = {"/sbin/filed_smoke.elf", "--execve-smoke"};
    pacha_fd_t process = -1;
    int status = seed0root_exec_native_service_args(filed_endpoint_fd, argv[0],
        &bootstrap, sizeof(bootstrap), grants, 1, 0x5eed1100u,
        argv, 2, "PACHA_FILED_EXEC_SMOKE=1", &process);
    struct seed0root_wait_result waited = {0};
    if (!status) status = seed0root_wait_process(process, "filed storage ABI smoke", &waited);
    if (process >= 16) (void)pacha_fd_close(process);
    printf("[seed0root] filed storage ABI smoke status=%d checks-process-exit=%llu\n",
        status, (unsigned long long)waited.exit_code);
    if (status) return status;
    const char *native_argv[] = {"/sbin/native_fs_smoke.elf"};
    /* Public native self-exec must be able to pass the same client endpoint
     * to its replacement child. This adds no filesystem/server authority. */
    const struct pacha_process_fd_grant native_grants[] = {
        PACHA_LAUNCH_GRANT(filed_endpoint_fd, 240,
            PACHA_LAUNCH_CLIENT | PACHA_FD_RIGHT_TRANSFER)};
    process = -1;
    memset(&waited, 0, sizeof(waited));
    status = seed0root_exec_native_service_args(filed_endpoint_fd, native_argv[0],
        &bootstrap, sizeof(bootstrap), native_grants, 1, 0x5eed1101u,
        native_argv, 1, "PACHA_NATIVE_FS_PARENT=1", &process);
    if (!status) status = seed0root_wait_process(process, "native public filesystem smoke", &waited);
    if (process >= 16) (void)pacha_fd_close(process);
    printf("[seed0root] native public filesystem smoke status=%d parent-exit=%llu\n",
        status, (unsigned long long)waited.exit_code);
    return status;
}

static int seed0root_register_service_endpoint(
    pacha_fd_t filed_endpoint_fd,
    uint32_t op,
    pacha_fd_t service_endpoint_fd,
    uint64_t request_id)
{
    struct pacha_ipc_msg reply;
    pacha_service_envelope_t header;
    memset(&reply, 0, sizeof(reply));
    memset(&header, 0, sizeof(header));
    return seed0root_filed_service_call(filed_endpoint_fd, op, request_id,
        0, service_endpoint_fd,
        PACHA_LAUNCH_CLIENT | PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SET_FLAGS,
        &reply, &header);
}

static int seed0root_wait_service_ready(pacha_fd_t channel_fd, uint64_t magic, const char *name)
{
    struct pacha_ipc_msg msg;
    memset(&msg, 0, sizeof(msg));
    const int status = recv_ipc_wait(channel_fd, &msg);
    (void)pacha_fd_close(channel_fd);
    if (status != 0 || msg.word0 != magic || msg.word1 != 0 || msg.fd_count != 0) {
        fprintf(stderr, "[seed0root] %s ready failed status=%d service_status=%lld magic=0x%llx\n",
            name, status, (long long)msg.word1, (unsigned long long)msg.word0);
        return status != 0 ? status : -5;
    }
    return 0;
}

#if defined(SEED0ROOT_GPUD_RESTART_TEST) && SEED0ROOT_GPUD_RESTART_TEST
static int seed0root_test_gpud_restart(pacha_fd_t filed_endpoint_fd, pacha_fd_t control_fd)
{
    const uint64_t deadline = seed0root_now_ns() + 60000000000ull;
    const pacha_fd_t timer = pacha_timerfd_create(100000000, 100000000,
        PACHA_FD_RIGHT_READ | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL |
            PACHA_FD_RIGHT_CLOSE,
        0);
    int status = timer >= 16 ? 0 : -5;
    int requested = 0;
    while (status == 0 && seed0root_now_ns() < deadline) {
        char marker[8] = {0};
        if (seed0root_read_filed_text(filed_endpoint_fd,
                "/tmp/gpud-restart-ready", marker, sizeof(marker)) == 0 &&
            strcmp(marker, "1\n") == 0) {
            requested = 1;
            break;
        }
        struct pacha_pollfd tick = {
            .fd = timer,
            .events = PACHA_FD_EVENT_READABLE,
        };
        uint64_t expirations = 0;
        if (pacha_fd_wait_many(&tick, 1, PACHA_FD_WAIT_FOREVER) != 1 ||
            pacha_fd_read(timer, &expirations, sizeof(expirations)) !=
                (long)sizeof(expirations))
            status = -5;
    }
    if (timer >= 16)
        (void)pacha_fd_close(timer);
    if (status == 0 && !requested)
        status = -110;

    const struct pacha_ipc_msg request = {
        .word0 = GPUD_CONTROL_FORCE_RESTART_MAGIC,
        .word1 = 1,
    };
    if (status == 0)
        status = pacha_ipc_send(control_fd, &request);
    struct pacha_ipc_msg reply;
    memset(&reply, 0, sizeof(reply));
    if (status == 0) status = recv_ipc_wait(control_fd, &reply);
    if (status == 0 &&
        (reply.word0 != GPUD_CONTROL_RESTARTED_MAGIC || reply.word1 != 2 ||
         reply.word2 != 1 || reply.word3 != 0 || reply.fd_count != 0))
        status = -5;
    printf("GPUD_SANDBOX_RESTART_TEST=%s old=1 new=%llu\n",
        status == 0 ? "PASS" : "FAIL", (unsigned long long)reply.word1);
    fflush(stdout);
    return status;
}
#endif

static int seed0root_start_unixd(pacha_fd_t filed_endpoint_fd, pacha_fd_t filed_path_fd, pacha_fd_t *out_admin)
{
    *out_admin = -1;
    const pacha_fd_t admin = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (admin < 16) return -5;
    struct pacha_ipc_channel_pair ready = { .a = -1, .b = -1 };
    if (pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0) != 0) {
        (void)pacha_fd_close(admin);
        return -5;
    }
    const struct unix_boot_config config = { .magic = UNIX_BOOT_MAGIC,
        .size = sizeof(struct unix_boot_config), .admin_endpoint = SEED0ROOT_SERVICE_ENDPOINT_FD,
        .filed_path_channel = 234,
        .ready_channel = SEED0ROOT_SERVICE_READY_FD };
    const struct pacha_process_fd_grant grants[] = {
        PACHA_LAUNCH_GRANT(admin, SEED0ROOT_SERVICE_ENDPOINT_FD, PACHA_LAUNCH_SERVER),
        PACHA_LAUNCH_GRANT(ready.b, SEED0ROOT_SERVICE_READY_FD, PACHA_LAUNCH_SIGNAL),
        { .source_fd = (uint64_t)filed_path_fd, .target_fd = 234,
          .rights = PACHA_LAUNCH_CLIENT, .flags = PACHA_FD_FLAG_PRIVATE | PACHA_FD_FLAG_CLOEXEC },
    };
    int status = seed0root_exec_native_service(filed_endpoint_fd, "/srv/unixd.elf",
        &config, sizeof(config), grants, 3, 0x5eed2010u);
    (void)pacha_fd_close(ready.b);
    if (status == 0) status = seed0root_wait_service_ready(ready.a, UNIX_READY_MAGIC, "unixd");
    else (void)pacha_fd_close(ready.a);
    if (status != 0) { (void)pacha_fd_close(admin); return status; }
    *out_admin = admin;
    return 0;
}

static int seed0root_start_logd(pacha_fd_t filed_endpoint_fd, pacha_fd_t *out_endpoint)
{
    *out_endpoint = -1;
    const pacha_fd_t endpoint = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (endpoint < 16) return endpoint;
    struct pacha_ipc_channel_pair ready = {.a = -1, .b = -1};
    int status = pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0);
    if (status != 0) {
        (void)pacha_fd_close(endpoint);
        return status;
    }
    const struct logd_boot_config config = {
        .magic = LOGD_BOOT_MAGIC,
        .size = sizeof(struct logd_boot_config),
        .endpoint_fd = SEED0ROOT_SERVICE_ENDPOINT_FD,
        .filed_endpoint_fd = 240,
        .ready_channel_fd = SEED0ROOT_SERVICE_READY_FD,
    };
    const struct pacha_process_fd_grant grants[] = {
        PACHA_LAUNCH_GRANT(endpoint, SEED0ROOT_SERVICE_ENDPOINT_FD,
            PACHA_LAUNCH_SERVER),
        PACHA_LAUNCH_GRANT(filed_endpoint_fd, 240, PACHA_LAUNCH_CLIENT),
        PACHA_LAUNCH_GRANT(ready.b, SEED0ROOT_SERVICE_READY_FD,
            PACHA_LAUNCH_SIGNAL),
    };
    status = seed0root_exec_native_service(filed_endpoint_fd, "/srv/logd.elf",
        &config, sizeof(config), grants, 3, 0x5eed2011u);
    (void)pacha_fd_close(ready.b);
    if (status == 0) {
        struct pacha_pollfd event = {
            .fd = ready.a,
            .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP,
        };
        /* An optional diagnostics daemon must never delay the live shell
         * indefinitely if its startup filesystem call fails to complete. */
        const long waited = pacha_fd_wait_many(&event, 1, 3000);
        if (waited == 1 && (event.revents & PACHA_FD_EVENT_READABLE))
            status = seed0root_wait_service_ready(ready.a, LOGD_READY_MAGIC, "logd");
        else {
            (void)pacha_fd_close(ready.a);
            status = -110;
        }
    } else (void)pacha_fd_close(ready.a);
    if (status != 0) {
        (void)pacha_fd_close(endpoint);
        return status;
    }
    *out_endpoint = endpoint;
    return 0;
}

/* A separate live profile may arm one generic display-class PCI capability.
 * This owner neither knows a GPU PCI ID nor starts a driver: gpud waits for
 * an explicit RAM command after SSH is available. Ambiguous hosts fail
 * closed rather than silently selecting a different physical GPU. */
static int seed0root_gpu_pci_metadata(const struct seed0root_root_devices *devices,
    int selected, struct kobox_linux_pci_topology *topology)
{
    const struct pacha_root_device_record *gpu = &devices->metadata.devices[selected];
    memset(topology, 0, sizeof(*topology));
    topology->segment = gpu->pci_segment;
    topology->bus = gpu->pci_bus;
    topology->devfn = gpu->pci_device * 8 + gpu->pci_function;
    /* Snapshot only BAR-less host/ISA companion metadata on the same bus.
     * gpud decides whether its verified driver needs this view. The native
     * owner neither selects a driver nor delegates companion control rights;
     * Linux-captured physical register state is never installed as policy. */
    for (uint64_t i = 0; i < devices->metadata.device_count; ++i) {
        const struct pacha_root_device_record *record = &devices->metadata.devices[i];
        if (record->resource_kind != PACHA_ROOT_DEVICE_PCI ||
            record->pci_segment != gpu->pci_segment || record->pci_bus != gpu->pci_bus ||
            (record->class_code != 0x060000 && record->class_code != 0x060100))
            continue;
        if (topology->metadata_count == KOBOX_PCI_METADATA_MAX)
            return -17;
        struct kobox_linux_pci_metadata *metadata =
            &topology->metadata[topology->metadata_count++];
        metadata->devfn = record->pci_device * 8 + record->pci_function;
        for (uint32_t offset = 0; offset < sizeof(metadata->config); offset += 4) {
            uint32_t value = 0;
            int status = pacha_capsule_pci_config_read(devices->fds[i], offset, 4, &value);
            if (status) return status;
            memcpy(metadata->config + offset, &value, sizeof(value));
        }
        if ((uint32_t)(metadata->config[0] | metadata->config[1] << 8) != record->vendor_id ||
            (uint32_t)(metadata->config[2] | metadata->config[3] << 8) != record->device_id ||
            (uint32_t)(metadata->config[9] | metadata->config[10] << 8 |
                       metadata->config[11] << 16) != record->class_code)
            return -71;
    }
    if (!kobox_pci_metadata_valid(topology))
        return -19;
    return 0;
}

static int seed0root_start_optional_gpu_probe(pacha_fd_t filed_fd,
    struct seed0root_root_devices *devices, pacha_fd_t log_fd,
    int network_started,
    pacha_fd_t *out_control_fd, pacha_fd_t *out_ready_fd)
{
    *out_control_fd = -1;
    *out_ready_fd = -1;
    char policy[384];
    int status = seed0root_read_filed_text(filed_fd,
        "/etc/pacha/gpu-probe.conf", policy, sizeof(policy));
    if (status == -2)
        return 0; /* The ordinary live image never arms the GPU. */
    if (status)
        return status;
    /* GOP can disappear during probe. Do not arm this profile without both
     * independent remote access and a RAM log sink. */
    char authorized_key[256];
    if (log_fd < 16 || !network_started ||
        seed0root_read_filed_text(filed_fd, "/root/.ssh/authorized_keys",
            authorized_key, sizeof(authorized_key)) != 0 ||
        strncmp(authorized_key, "ssh-ed25519 ", 12))
        return -19;
    struct gpud_boot_config config = {.magic = GPUD_BOOT_CONFIG_MAGIC,
        .size = sizeof(struct gpud_boot_config),
        .backend = GPUD_BACKEND_PCI_DRM_INSPECT,
        .device_fd = SEED0ROOT_SERVICE_DEVICE_FD,
        .filed_endpoint_fd = 240,
        .control_channel_fd = SEED0ROOT_SERVICE_NETD_FD,
        .ready_channel_fd = SEED0ROOT_SERVICE_READY_FD,
        .log_endpoint_fd = log_fd >= 16 ? SEED0ROOT_SERVICE_LOG_FD : 0};
    status = seed0root_parse_gpu_probe_policy(policy, &config);
    if (status)
        return status;
    int selected = -1;
    for (uint64_t i = 0; i < devices->metadata.device_count; ++i) {
        if ((devices->metadata.devices[i].class_code >> 16) != 3)
            continue;
        if (selected >= 0)
            return -17;
        selected = (int)i;
    }
    if (selected < 0)
        return -19;
    status = seed0root_gpu_pci_metadata(devices, selected, &config.pci_topology);
    if (status) {
        /* Optional metadata must not break drivers using only their device
         * grant. A driver requiring companions rejects the incomplete view
         * before releasing GOP, after its verified package selects it. */
        printf("[seed0root] GPU companion metadata unavailable status=%d\n", status);
        memset(&config.pci_topology, 0, sizeof(config.pci_topology));
    }
    struct pacha_capsule_info info = {0};
    status = pacha_capsule_query(devices->fds[selected], &info);
    if (status || info.kind != PACHA_CAPSULE_KIND_DEVICE ||
        !(info.flags & PACHA_CAPSULE_DMA_TRANSLATED) ||
        (info.flags & PACHA_CAPSULE_DMA_QUARANTINED))
        return status ? status : -13;
    struct pacha_ipc_channel_pair control = {.a = -1, .b = -1};
    struct pacha_ipc_channel_pair ready = {.a = -1, .b = -1};
    pacha_fd_t drm_endpoint = -1;
    status = pacha_ipc_channel_create(&control, seed0root_channel_rights, 0);
    if (!status && devices->display_ready.b >= 16) {
        ready = devices->display_ready;
        devices->display_ready = (struct pacha_ipc_channel_pair){.a = -1, .b = -1};
    } else if (!status) {
        status = pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0);
    }
    if (status)
        goto fail;
    drm_endpoint = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (drm_endpoint < 16) { status = -5; goto fail; }
    config.drm_endpoint_fd = SEED0ROOT_SERVICE_ENDPOINT_FD;
    struct pacha_process_fd_grant grants[8] = {
        {.source_fd=pressure_manager_export,.target_fd=PACHA_PRESSURE_EXPORT_FD,
            .rights=PACHA_FD_RIGHT_INSPECT|PACHA_FD_RIGHT_CLOSE|PACHA_FD_RIGHT_SEND|PACHA_FD_RIGHT_TRANSFER,
            .flags=PACHA_FD_FLAG_PRIVATE|PACHA_FD_FLAG_CLOEXEC},
        PACHA_LAUNCH_GRANT(devices->fds[selected], SEED0ROOT_SERVICE_DEVICE_FD,
            PACHA_LAUNCH_DEVICE_DRIVER | PACHA_FD_RIGHT_TRANSFER),
        PACHA_LAUNCH_GRANT(drm_endpoint, SEED0ROOT_SERVICE_ENDPOINT_FD,
            PACHA_LAUNCH_SERVER),
        PACHA_LAUNCH_GRANT(filed_fd, 240, PACHA_LAUNCH_CLIENT),
        PACHA_LAUNCH_GRANT(control.b, SEED0ROOT_SERVICE_NETD_FD,
            PACHA_LAUNCH_SERVER | PACHA_FD_RIGHT_SEND),
        PACHA_LAUNCH_GRANT(ready.b, SEED0ROOT_SERVICE_READY_FD,
            PACHA_LAUNCH_SIGNAL),
        PACHA_LAUNCH_GRANT(log_fd, SEED0ROOT_SERVICE_LOG_FD,
            PACHA_LAUNCH_SIGNAL | PACHA_FD_RIGHT_TRANSFER),
    };
    size_t grant_count = 7;
    if (devices->gpu_netd_endpoint >= 16) {
        config.netd_endpoint_fd = SEED0ROOT_SERVICE_INPUT_SOURCE_FD;
        grants[grant_count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
            devices->gpu_netd_endpoint, config.netd_endpoint_fd, PACHA_LAUNCH_SIGNAL);
    }
    status = seed0root_exec_native_service(filed_fd, "/srv/gpud.elf",
        &config, sizeof(config), grants, grant_count,
        0x5eed2012u);
    if (status)
        goto fail;
    status = seed0root_register_service_endpoint(filed_fd,
        FILED_SERVICE_GPUD_DRM, drm_endpoint, 0x5eed2013u);
    if (status)
        goto fail;
    (void)pacha_fd_close(drm_endpoint);
    drm_endpoint = -1;
    (void)pacha_fd_close(control.b);
    (void)pacha_fd_close(ready.b);
    *out_control_fd = control.a;
    *out_ready_fd = ready.a;
    printf("[seed0root] optional GPU inspection armed: display capability %d; no probe until RAM command\n",
        selected);
    return 0;
fail:
    if (drm_endpoint >= 16) (void)pacha_fd_close(drm_endpoint);
    if (control.a >= 16) (void)pacha_fd_close(control.a);
    if (control.b >= 16) (void)pacha_fd_close(control.b);
    if (ready.a >= 16) (void)pacha_fd_close(ready.a);
    if (ready.b >= 16) (void)pacha_fd_close(ready.b);
    return status;
}

/* Optional hardware: absence must not change ordinary desktop boot. Each
 * audio sandbox receives only its enumerated PCI capability, not discovery
 * rights or authority over another device. */
static int seed0root_launch_audio(pacha_fd_t filed, struct seed0root_root_devices *devices)
{
    const int index = seed0root_find_root_device(devices, 0x1af4, 0x1059, 0x1059);
    if (index < 0) return 0;
    struct pacha_ipc_channel_pair ready = {.a = -1, .b = -1};
    pacha_fd_t endpoint = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (endpoint < 16) return -12;
    int status = pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0);
    if (status) { (void)pacha_fd_close(endpoint); return status; }
    const struct audiod_boot_config config = {.magic = AUDIOD_BOOT_MAGIC,
        .size = sizeof(config), .device_fd = SEED0ROOT_SERVICE_DEVICE_FD,
        .filed_fd = 240, .endpoint_fd = SEED0ROOT_SERVICE_ENDPOINT_FD,
        .ready_fd = SEED0ROOT_SERVICE_READY_FD};
    const struct pacha_process_fd_grant grants[] = {
        PACHA_LAUNCH_GRANT(devices->fds[index], SEED0ROOT_SERVICE_DEVICE_FD,
            PACHA_LAUNCH_DEVICE_DRIVER | PACHA_FD_RIGHT_TRANSFER),
        PACHA_LAUNCH_GRANT(endpoint, SEED0ROOT_SERVICE_ENDPOINT_FD, PACHA_LAUNCH_SERVER),
        PACHA_LAUNCH_GRANT(ready.b, SEED0ROOT_SERVICE_READY_FD, PACHA_LAUNCH_SIGNAL),
        PACHA_LAUNCH_GRANT(filed, 240, PACHA_LAUNCH_CLIENT),
    };
    status = seed0root_exec_native_service(filed, "/srv/audiod.elf",
        &config, sizeof(config), grants, 4, 0x5eed2014u);
    (void)pacha_fd_close(ready.b);
    if (!status) status = seed0root_wait_service_ready(ready.a, AUDIOD_READY_MAGIC, "audiod");
    else (void)pacha_fd_close(ready.a);
    if (!status) status = seed0root_register_service_endpoint(filed,
        FILED_SERVICE_AUDIOD_PCM, endpoint, 0x5eed2015u);
    (void)pacha_fd_close(endpoint);
    return status;
}

static int seed0root_launch_power(pacha_fd_t filed, struct seed0root_root_devices *devices,
    pacha_fd_t log_fd, pacha_fd_t netd, pacha_fd_t input_source)
{
    for (size_t i = 0; i < devices->metadata.device_count; i++) {
        const struct pacha_root_device_record *record = &devices->metadata.devices[i];
        if (record->resource_kind != PACHA_ROOT_DEVICE_PLATFORM ||
            record->platform_kind != PACHA_PLATFORM_DEVICE_ACPI_EC) continue;
        if (devices->acpi_tables_fd < 16 || !devices->acpi_tables_bytes || devices->acpi_pci_fd < 16) return -22;
        struct powerd_boot_config config = {.size = sizeof(config),
            .device_fd = SEED0ROOT_SERVICE_DEVICE_FD, .filed_fd = 240,
            .netd_fd = netd >= 16 ? SEED0ROOT_SERVICE_NETD_FD : 0,
            .pci_fd = SEED0ROOT_SERVICE_DEVICE_FD + 2, .pci_bytes = devices->acpi_pci_bytes,
            .tables_fd = SEED0ROOT_SERVICE_DEVICE_FD + 1, .tables_bytes = devices->acpi_tables_bytes,
            .log_fd = log_fd >= 16 ? SEED0ROOT_SERVICE_LOG_FD : 0};
        struct pacha_process_fd_grant grants[9 + POWERD_I2C_CANDIDATES] = {
            PACHA_LAUNCH_GRANT(devices->fds[i], config.device_fd,
                PH_PLATFORM_CONTROLLER_RIGHTS | PACHA_FD_RIGHT_CONFIG_READ | PACHA_FD_RIGHT_CONFIG_WRITE | PACHA_FD_RIGHT_TRANSFER),
            PACHA_LAUNCH_GRANT(devices->acpi_tables_fd, config.tables_fd,
                PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER),
            PACHA_LAUNCH_GRANT(devices->acpi_pci_fd, config.pci_fd,
                PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER),
            PACHA_LAUNCH_GRANT(filed, config.filed_fd, PACHA_LAUNCH_CLIENT),
        };
        size_t count = 4;
        size_t candidate = 0;
        for (size_t j = 0; j < devices->metadata.device_count && candidate < POWERD_I2C_CANDIDATES; ++j) {
            const struct pacha_root_device_record *pci = &devices->metadata.devices[j];
            if (pci->resource_kind != PACHA_ROOT_DEVICE_PCI || pci->vendor_id != 0x8086 ||
                pci->device_id < 0xa0e8 || pci->device_id > 0xa0eb || (pci->class_code >> 8) != 0x0c80)
                continue;
            unsigned fd = SEED0ROOT_SERVICE_DEVICE_FD + 3 + candidate;
            config.i2c[candidate++] = (struct powerd_i2c_candidate){
                .fd = fd, .segment = pci->pci_segment, .bus = pci->pci_bus,
                .devfn = pci->pci_device << 3 | pci->pci_function};
            grants[count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(devices->fds[j],
                fd, PACHA_LAUNCH_DEVICE_DRIVER | PACHA_FD_RIGHT_TRANSFER);
        }
        for (size_t j = 0; candidate && j < devices->metadata.device_count; ++j) {
            const struct pacha_root_device_record *gpio = &devices->metadata.devices[j];
            if (gpio->resource_kind != PACHA_ROOT_DEVICE_PLATFORM ||
                gpio->platform_kind != PACHA_PLATFORM_DEVICE_GPIO) continue;
            struct pacha_fd_info info;
            if (pacha_fd_get_info(devices->fds[j], &info)) return -EIO;
            config.gpio_irq = (info.rights & PH_GPIO_IRQ_RIGHTS) == PH_GPIO_IRQ_RIGHTS;
            config.gpio_fd = SEED0ROOT_SERVICE_DEVICE_FD + 3 + POWERD_I2C_CANDIDATES;
            grants[count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(devices->fds[j],
                config.gpio_fd, PH_GPIO_MMIO_RIGHTS | (config.gpio_irq ? PH_GPIO_IRQ_RIGHTS : 0) | PACHA_FD_RIGHT_TRANSFER);
            break;
        }
        if (candidate && input_source >= 16) {
            config.input_source_fd = SEED0ROOT_SERVICE_INPUT_SOURCE_FD;
            grants[count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
                input_source, config.input_source_fd, PACHA_LAUNCH_CLIENT);
        }
        if (config.log_fd)
            grants[count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
                log_fd, config.log_fd, PACHA_LAUNCH_SIGNAL | PACHA_FD_RIGHT_TRANSFER);
        if (config.netd_fd)
            grants[count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
                netd, config.netd_fd, PACHA_LAUNCH_SIGNAL);
        if (!pacha_ipc_channel_create(&devices->display_ready, seed0root_channel_rights, 0)) {
            config.display_ready_fd = SEED0ROOT_SERVICE_READY_FD;
            grants[count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
                devices->display_ready.a, config.display_ready_fd, PACHA_LAUNCH_SERVER);
        }
        return seed0root_exec_native_service(filed, "/srv/powerd.elf", &config, sizeof(config),
            grants, count, 0x5eed2016u);
    }
    return -ENODEV;
}

static int seed0root_launch_root_services(
    pacha_fd_t filed_endpoint_fd,
    struct seed0root_root_devices *devices,
    pacha_fd_t *out_gpud_control_fd,
    int live_mode,
    int installer_mode,
    int installed_base_mode,
    int interactive_console,
    pacha_fd_t log_endpoint_fd,
    pacha_fd_t *out_live_termd_fd,
    pacha_fd_t *out_live_inputd_fd,
    struct seed0root_live_usb_ready *out_live_usb_ready,
    uint64_t *out_linux_clients)
{
    if (out_gpud_control_fd == NULL ||
        ((live_mode || interactive_console) &&
            (out_live_termd_fd == NULL || out_live_inputd_fd == NULL)) ||
        (live_mode && out_live_usb_ready == NULL))
        return -22;
    *out_gpud_control_fd = -1;
    if (out_linux_clients != NULL) *out_linux_clients = 0;
    if (out_live_termd_fd) *out_live_termd_fd = -1;
    if (out_live_inputd_fd) *out_live_inputd_fd = -1;
    enum {
        VIRTIO_VENDOR = 0x1af4,
        CONSOLE_LEGACY = 0x1003, CONSOLE_MODERN = 0x1043,
        GPU_LEGACY = 0x1010, GPU_MODERN = 0x1050,
        INPUT_MODERN = 0x1052,
    };
    int status = 0;
    pacha_fd_t termd_endpoint = -1, netd_endpoint = -1, gpud_drm_endpoint = -1;
    pacha_fd_t inputd_endpoint = -1, input_source_endpoint = -1;
    struct pacha_ipc_channel_pair ready = { .a = -1, .b = -1 };
    struct pacha_ipc_channel_pair gpud_control = { .a = -1, .b = -1 };

    const int console = seed0root_find_root_device(devices, VIRTIO_VENDOR,
        CONSOLE_LEGACY, CONSOLE_MODERN);
    termd_endpoint = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (termd_endpoint < 16 ||
        pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0) != 0) {
        status = -5;
        goto out;
    }
    struct termd_boot_config termd_cfg;
    memset(&termd_cfg, 0, sizeof(termd_cfg));
    termd_cfg.magic = TERMD_BOOT_CONFIG_MAGIC;
    termd_cfg.size = sizeof(termd_cfg);
    termd_cfg.tty_endpoint_fd = SEED0ROOT_SERVICE_ENDPOINT_FD;
    termd_cfg.device_fd = console >= 0 ? SEED0ROOT_SERVICE_DEVICE_FD : 0;
    termd_cfg.ready_channel_fd = SEED0ROOT_SERVICE_READY_FD;
    const struct pacha_process_fd_grant termd_grants[] = {
        PACHA_LAUNCH_GRANT(termd_endpoint, SEED0ROOT_SERVICE_ENDPOINT_FD, PACHA_LAUNCH_SERVER),
        PACHA_LAUNCH_GRANT(ready.b, SEED0ROOT_SERVICE_READY_FD, PACHA_LAUNCH_SIGNAL),
        PACHA_LAUNCH_GRANT(filed_endpoint_fd, 240, PACHA_LAUNCH_CLIENT),
        PACHA_LAUNCH_GRANT(console >= 0 ? devices->fds[console] : -1,
            SEED0ROOT_SERVICE_DEVICE_FD, PACHA_LAUNCH_DEVICE_DRIVER),
    };
    const uint64_t termd_count = console >= 0 ? 4 : 3;
    status = seed0root_exec_native_service(filed_endpoint_fd, "/srv/termd.elf",
        &termd_cfg, sizeof(termd_cfg), termd_grants, termd_count,
        0x5eed2001u);
    (void)pacha_fd_close(ready.b); ready.b = -1;
    if (status != 0) goto out;
    status = seed0root_register_service_endpoint(filed_endpoint_fd,
        FILED_SERVICE_TERMD_TTY, termd_endpoint, 0x5eed2002u);
    if (status != 0) goto out;
    { const pacha_fd_t ready_fd = ready.a; ready.a = -1;
      status = seed0root_wait_service_ready(ready_fd, TERMD_BOOT_READY_MAGIC, "termd"); }
    if (status != 0) goto out;
    if (out_linux_clients != NULL)
        *out_linux_clients |= FILED_EXEC_SERVICE_TERMD;

    {
        const int net = seed0root_find_root_network(devices);
        if (net >= 0) {
        struct pacha_ipc_channel_pair net_ready = {.a = -1, .b = -1};
        if (live_mode) {
            out_live_usb_ready->net_state = 1;
            status = pacha_ipc_channel_create(&net_ready,
                seed0root_channel_rights, 0);
            if (status != 0) goto out;
        }
        netd_endpoint = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
        if (netd_endpoint < 16) {
            if (net_ready.a >= 16) (void)pacha_fd_close(net_ready.a);
            if (net_ready.b >= 16) (void)pacha_fd_close(net_ready.b);
            status = -5;
            goto out;
        }
        struct netd_boot_config netd_cfg;
        memset(&netd_cfg, 0, sizeof(netd_cfg));
        netd_cfg.magic = NETD_BOOT_CONFIG_MAGIC;
        netd_cfg.size = sizeof(netd_cfg);
        netd_cfg.device_fd = SEED0ROOT_SERVICE_DEVICE_FD;
        netd_cfg.filed_endpoint_fd = 240;
        netd_cfg.socket_endpoint_fd = SEED0ROOT_SERVICE_ENDPOINT_FD;
        netd_cfg.status_channel_fd = live_mode ? SEED0ROOT_SERVICE_READY_FD : 0;
        netd_cfg.log_endpoint_fd = live_mode && log_endpoint_fd >= 16 ?
            SEED0ROOT_SERVICE_LOG_FD : 0;
        /* netd owns network policy; this handoff grants an Ethernet function. */
        const struct pacha_process_fd_grant netd_grants[] = {
        {.source_fd=pressure_manager_export,.target_fd=PACHA_PRESSURE_EXPORT_FD,
            .rights=PACHA_FD_RIGHT_INSPECT|PACHA_FD_RIGHT_CLOSE|PACHA_FD_RIGHT_SEND|PACHA_FD_RIGHT_TRANSFER,
            .flags=PACHA_FD_FLAG_PRIVATE|PACHA_FD_FLAG_CLOEXEC},
            PACHA_LAUNCH_GRANT(devices->fds[net], SEED0ROOT_SERVICE_DEVICE_FD,
                PACHA_LAUNCH_DEVICE_DRIVER | PACHA_FD_RIGHT_TRANSFER),
            PACHA_LAUNCH_GRANT(netd_endpoint, SEED0ROOT_SERVICE_ENDPOINT_FD, PACHA_LAUNCH_SERVER),
            PACHA_LAUNCH_GRANT(filed_endpoint_fd, 240, PACHA_LAUNCH_CLIENT),
            PACHA_LAUNCH_GRANT(net_ready.b, SEED0ROOT_SERVICE_READY_FD,
                PACHA_LAUNCH_SIGNAL),
            PACHA_LAUNCH_GRANT(log_endpoint_fd, SEED0ROOT_SERVICE_LOG_FD,
                PACHA_LAUNCH_SIGNAL | PACHA_FD_RIGHT_TRANSFER),
        };
        status = seed0root_exec_native_service(filed_endpoint_fd, "/srv/netd.elf",
            &netd_cfg, sizeof(netd_cfg), netd_grants,
            live_mode ? (log_endpoint_fd >= 16 ? 6 : 5) : 4,
            0x5eed2003u);
        if (net_ready.b >= 16) (void)pacha_fd_close(net_ready.b);
        if (status == 0)
            status = seed0root_register_service_endpoint(filed_endpoint_fd,
                FILED_SERVICE_NETD_SOCKET, netd_endpoint, 0x5eed2004u);
        if (status != 0) {
            printf("[seed0root] optional netd launch failed status=%d; boot continues offline\n",
                status);
            if (net_ready.a >= 16)
                (void)pacha_fd_close(net_ready.a);
            if (live_mode) {
                out_live_usb_ready->net_state = 3;
                out_live_usb_ready->net_status = status;
                out_live_usb_ready->net_stage = 0;
            }
            (void)pacha_fd_close(netd_endpoint);
            netd_endpoint = -1;
            status = 0;
        } else {
            if (out_linux_clients != NULL)
                *out_linux_clients |= FILED_EXEC_SERVICE_NETD;
            if (live_mode) {
                out_live_usb_ready->net_fd = net_ready.a;
                printf("[seed0root] live Ethernet service started independently of ash\n");
            }
        }
        } else {
            printf("[seed0root] no Ethernet capability; boot continues offline\n");
            fflush(stdout);
        }
    }

#if defined(SEED0ROOT_LPR_THREAD_SIGNAL_TEST) && SEED0ROOT_LPR_THREAD_SIGNAL_TEST
    /* This LPR-only gate must remain runnable without a DRM core package. */
    goto out;
#endif

    int input_slots[SEED0ROOT_NATIVE_MAX_TRANSFER_FDS];
    uint64_t input_count = 0;
    for (uint64_t i = 0; i < devices->metadata.device_count; i++) {
        if (devices->metadata.devices[i].vendor_id == VIRTIO_VENDOR &&
            devices->metadata.devices[i].device_id == INPUT_MODERN) {
            if (input_count == SEED0ROOT_NATIVE_MAX_TRANSFER_FDS) {
                status = -7;
                goto out;
            }
            input_slots[input_count++] = (int)i;
        }
    }
    if (input_count + 5 > SEED0ROOT_NATIVE_MAX_TRANSFER_FDS ||
        pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0) != 0) {
        status = -7;
        goto out;
    }
    inputd_endpoint = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (inputd_endpoint < 16) { status = -5; goto out; }
    input_source_endpoint = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (input_source_endpoint < 16) { status = -5; goto out; }
    unsigned char input_blob[INPUTD_BOOT_CONFIG_MAX_BYTES];
    memset(input_blob, 0, sizeof(input_blob));
    struct inputd_boot_config *input_cfg = (struct inputd_boot_config *)input_blob;
    const uint64_t input_size = sizeof(*input_cfg) +
        input_count * sizeof(struct inputd_device_config);
    input_cfg->magic = INPUTD_BOOT_CONFIG_MAGIC;
    input_cfg->header_size = sizeof(*input_cfg);
    input_cfg->total_size = input_size;
    input_cfg->input_endpoint_fd = SEED0ROOT_SERVICE_ENDPOINT_FD;
    input_cfg->ready_channel_fd = SEED0ROOT_SERVICE_READY_FD;
    /* Input publication does not require a network service.  Only advertise
     * the optional client endpoint when netd was actually started. */
    input_cfg->netd_endpoint_fd = netd_endpoint >= 16 ?
        SEED0ROOT_SERVICE_NETD_FD : 0;
    input_cfg->source_endpoint_fd = SEED0ROOT_SERVICE_INPUT_SOURCE_FD;
    input_cfg->device_count = (uint32_t)input_count;
    input_cfg->device_record_size = sizeof(struct inputd_device_config);
    input_cfg->devices_offset = sizeof(*input_cfg);
    struct inputd_device_config *records =
        (struct inputd_device_config *)(input_blob + input_cfg->devices_offset);
    struct pacha_process_fd_grant input_grants[SEED0ROOT_NATIVE_MAX_TRANSFER_FDS];
    for (uint64_t i = 0; i < input_count; i++) {
        const int slot = input_slots[i];
        const struct pacha_root_device_record *src = &devices->metadata.devices[slot];
        records[i] = (struct inputd_device_config) {
            .device_fd = SEED0ROOT_SERVICE_DEVICE_FD + i,
            .resource_id = src->resource_id,
            .pci_segment = src->pci_segment, .pci_bus = src->pci_bus,
            .pci_device = src->pci_device, .pci_function = src->pci_function,
            .vendor_id = (uint32_t)src->vendor_id,
            .device_id = (uint32_t)src->device_id,
            .subsystem_id = (uint32_t)src->subsystem_id,
        };
        input_grants[i] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
            devices->fds[slot], SEED0ROOT_SERVICE_DEVICE_FD + i, PACHA_LAUNCH_DEVICE_DRIVER);
    }
    uint64_t input_grant_count = input_count;
    input_grants[input_grant_count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
        inputd_endpoint, SEED0ROOT_SERVICE_ENDPOINT_FD, PACHA_LAUNCH_SERVER);
    input_grants[input_grant_count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
        ready.b, SEED0ROOT_SERVICE_READY_FD, PACHA_LAUNCH_SIGNAL);
    if (netd_endpoint >= 16)
        input_grants[input_grant_count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
            netd_endpoint, SEED0ROOT_SERVICE_NETD_FD, PACHA_LAUNCH_SIGNAL);
    input_grants[input_grant_count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
        filed_endpoint_fd, 240, PACHA_LAUNCH_CLIENT);
    input_grants[input_grant_count++] = (struct pacha_process_fd_grant)PACHA_LAUNCH_GRANT(
        input_source_endpoint, SEED0ROOT_SERVICE_INPUT_SOURCE_FD, PACHA_LAUNCH_SERVER);
    status = seed0root_exec_native_service(filed_endpoint_fd, "/srv/inputd.elf",
        input_blob, input_size, input_grants, input_grant_count,
        0x5eed2007u);
    (void)pacha_fd_close(ready.b); ready.b = -1;
    if (status != 0) goto out;
    status = seed0root_register_service_endpoint(filed_endpoint_fd,
        FILED_SERVICE_INPUTD_INPUT, inputd_endpoint, 0x5eed2008u);
    if (status != 0) goto out;
    { const pacha_fd_t ready_fd = ready.a; ready.a = -1;
      status = seed0root_wait_service_ready(ready_fd, INPUTD_BOOT_READY_MAGIC, "inputd"); }
    if (status != 0) goto out;
    const int power_status = seed0root_launch_power(filed_endpoint_fd, devices, log_endpoint_fd, netd_endpoint, input_source_endpoint);
    if (log_endpoint_fd >= 16) {
        char message[120];
        int length = snprintf(message, sizeof(message),
            "EC handoff: tables=%llu PCI=%llu launch=%d",
            (unsigned long long)devices->acpi_tables_bytes,
            (unsigned long long)devices->acpi_pci_bytes, power_status);
        if (length > 0 && (size_t)length < sizeof(message))
            (void)pacha_log_emit(log_endpoint_fd, PACHA_LOG_SOURCE_KOBOX2_POWER, message, (size_t)length);
    }
    if (power_status) printf("[seed0root] ACPI power service launch failed status=%d\n", power_status);
    status = seed0root_launch_audio(filed_endpoint_fd, devices);
    if (status != 0) goto out;
    if (out_linux_clients != NULL)
        *out_linux_clients |= FILED_EXEC_SERVICE_INPUTD;
    /* Inputd owns the evdev names before a USB controller can publish input.
     * Neither its startup nor USB enumeration depends on DRM readiness. */
    for (uint64_t slot = 0; slot < devices->metadata.device_count; slot++) {
        const struct pacha_root_device_record *record = &devices->metadata.devices[slot];
        if (record->resource_kind != PACHA_ROOT_DEVICE_PLATFORM ||
            record->platform_kind != PACHA_PLATFORM_DEVICE_I8042) continue;
        if (pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0)) {
            status = -5; goto out;
        }
        const struct usbd_boot_config ps2_config = {
            .magic = USBD_BOOT_CONFIG_MAGIC, .size = sizeof(ps2_config),
            .device_fd = SEED0ROOT_SERVICE_DEVICE_FD, .filed_endpoint_fd = 240,
            .ready_channel_fd = SEED0ROOT_SERVICE_READY_FD,
            .input_source_endpoint_fd = SEED0ROOT_SERVICE_INPUT_SOURCE_FD,
            .resource_id = record->resource_id, .kind = USBD_KIND_PS2,
        };
        const struct pacha_process_fd_grant grants[] = {
            PACHA_LAUNCH_GRANT(devices->fds[slot], SEED0ROOT_SERVICE_DEVICE_FD,
                PH_PLATFORM_CONTROLLER_RIGHTS | PACHA_FD_RIGHT_TRANSFER),
            PACHA_LAUNCH_GRANT(ready.b, SEED0ROOT_SERVICE_READY_FD, PACHA_LAUNCH_SIGNAL),
            PACHA_LAUNCH_GRANT(filed_endpoint_fd, 240, PACHA_LAUNCH_CLIENT),
            PACHA_LAUNCH_GRANT(input_source_endpoint, SEED0ROOT_SERVICE_INPUT_SOURCE_FD,
                PACHA_LAUNCH_CLIENT),
        };
        status = seed0root_exec_native_service(filed_endpoint_fd, "/srv/usbd.elf",
            &ps2_config, sizeof(ps2_config), grants, sizeof(grants)/sizeof(grants[0]),
            0x5eed6000u + slot);
        (void)pacha_fd_close(ready.b); ready.b = -1;
        if (status) goto out;
        const pacha_fd_t ready_fd = ready.a; ready.a = -1;
        status = seed0root_wait_service_ready(ready_fd, USBD_BOOT_READY_MAGIC, "ps2d");
        if (status) goto out;
        printf("[seed0root] PS/2 keyboard controller ready platform=%llu\n",
            (unsigned long long)record->resource_id);
    }
    for (uint64_t xhci = 0; xhci < devices->metadata.device_count; xhci++) {
        if (devices->metadata.devices[xhci].class_code != 0x0c0330)
            continue;
        struct pacha_ipc_channel_pair installer = {.a = -1, .b = -1};
        if (live_mode && installer_mode &&
            pacha_ipc_channel_create(&installer,
                seed0root_channel_rights, 0) != 0) {
            status = -5; goto out;
        }
        if (pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0) != 0) {
            if (installer.a >= 16) (void)pacha_fd_close(installer.a);
            if (installer.b >= 16) (void)pacha_fd_close(installer.b);
            status = -5;
            goto out;
        }
        const struct usbd_boot_config usbd_cfg = {
            .magic = USBD_BOOT_CONFIG_MAGIC,
            .size = sizeof(struct usbd_boot_config),
            .device_fd = SEED0ROOT_SERVICE_DEVICE_FD,
            .filed_endpoint_fd = 240,
            .ready_channel_fd = SEED0ROOT_SERVICE_READY_FD,
            .input_source_endpoint_fd = SEED0ROOT_SERVICE_INPUT_SOURCE_FD,
            .installer_channel_fd = installer.b >= 16 ?
                SEED0ROOT_SERVICE_INSTALLER_FD : 0,
            .kind = USBD_KIND_USB_XHCI,
            .resource_id = devices->metadata.devices[xhci].resource_id,
            .pci_segment = devices->metadata.devices[xhci].pci_segment,
            .pci_bus = devices->metadata.devices[xhci].pci_bus,
            .pci_device = devices->metadata.devices[xhci].pci_device,
            .pci_function = devices->metadata.devices[xhci].pci_function,
        };
        struct pacha_process_fd_grant usbd_grants[5] = {
            PACHA_LAUNCH_GRANT(devices->fds[xhci], SEED0ROOT_SERVICE_DEVICE_FD,
                PACHA_LAUNCH_DEVICE_DRIVER | PACHA_FD_RIGHT_TRANSFER),
            PACHA_LAUNCH_GRANT(ready.b, SEED0ROOT_SERVICE_READY_FD, PACHA_LAUNCH_SIGNAL),
            PACHA_LAUNCH_GRANT(filed_endpoint_fd, 240, PACHA_LAUNCH_CLIENT),
            PACHA_LAUNCH_GRANT(input_source_endpoint, SEED0ROOT_SERVICE_INPUT_SOURCE_FD,
                PACHA_LAUNCH_CLIENT),
        };
        uint64_t usbd_grant_count = 4;
        if (installer.b >= 16)
            usbd_grants[usbd_grant_count++] = (struct pacha_process_fd_grant)
                PACHA_LAUNCH_GRANT(installer.b,
                    SEED0ROOT_SERVICE_INSTALLER_FD,
                    PACHA_LAUNCH_SIGNAL | PACHA_FD_RIGHT_RECV);
        status = seed0root_exec_native_service(filed_endpoint_fd, "/srv/usbd.elf",
            &usbd_cfg, sizeof(usbd_cfg), usbd_grants,
            usbd_grant_count, 0x5eed3000u + xhci);
        (void)pacha_fd_close(ready.b); ready.b = -1;
        if (installer.b >= 16) (void)pacha_fd_close(installer.b);
        if (status != 0) {
            if (installer.a >= 16) (void)pacha_fd_close(installer.a);
            goto out;
        }
        if (installer.a >= 16) {
            struct seed0root_installer_source *source =
                &out_live_usb_ready->installer_sources[
                    out_live_usb_ready->installer_count++];
            *source = (struct seed0root_installer_source){
                .fd = installer.a, .kind = USBD_KIND_USB_XHCI,
                .resource_id = usbd_cfg.resource_id};
        }
        if (live_mode) {
            if (out_live_usb_ready->count == out_live_usb_ready->capacity) {
                status = -7;
                goto out;
            }
            const size_t slot = out_live_usb_ready->count++;
            out_live_usb_ready->fds[slot] = ready.a;
            ready.a = -1;
            // USB enumeration may involve real hubs and composite devices.
            // Its ready signal is still checked, but must not gate GOP/ash.
            printf("[seed0root] usbd slot %zu PCI %u:%u.%u started; waiting asynchronously\n",
                slot, devices->metadata.devices[xhci].pci_bus,
                devices->metadata.devices[xhci].pci_device,
                devices->metadata.devices[xhci].pci_function);
            fflush(stdout);
        } else {
            const pacha_fd_t ready_fd = ready.a; ready.a = -1;
            status = seed0root_wait_service_ready(ready_fd, USBD_BOOT_READY_MAGIC, "usbd");
            if (status != 0) goto out;
        }
    }
    if (live_mode && installer_mode) {
        out_live_usb_ready->usb_count = out_live_usb_ready->count;
        for (uint64_t slot = 0; slot < devices->metadata.device_count; slot++) {
            /* Class matching selects a generic NVMe controller capability;
             * no PCI vendor/device ID or board topology enters boot policy. */
            if (devices->metadata.devices[slot].class_code != 0x010802)
                continue;
            if (out_live_usb_ready->count == out_live_usb_ready->capacity) {
                status = -7; goto out;
            }
            struct pacha_ipc_channel_pair installer = {.a = -1, .b = -1};
            status = pacha_ipc_channel_create(&installer,
                seed0root_channel_rights, 0);
            if (status) goto out;
            status = pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0);
            if (status) {
                (void)pacha_fd_close(installer.a);
                (void)pacha_fd_close(installer.b);
                goto out;
            }
            const struct usbd_boot_config nvme_cfg = {
                .magic = USBD_BOOT_CONFIG_MAGIC,
                .size = sizeof(struct usbd_boot_config),
                .kind = USBD_KIND_NVME,
                .device_fd = SEED0ROOT_SERVICE_DEVICE_FD,
                .filed_endpoint_fd = 240,
                .ready_channel_fd = SEED0ROOT_SERVICE_READY_FD,
                .installer_channel_fd = SEED0ROOT_SERVICE_INSTALLER_FD,
                .resource_id = devices->metadata.devices[slot].resource_id,
                .pci_segment = devices->metadata.devices[slot].pci_segment,
                .pci_bus = devices->metadata.devices[slot].pci_bus,
                .pci_device = devices->metadata.devices[slot].pci_device,
                .pci_function = devices->metadata.devices[slot].pci_function,
            };
            const struct pacha_process_fd_grant grants[] = {
                PACHA_LAUNCH_GRANT(devices->fds[slot], SEED0ROOT_SERVICE_DEVICE_FD,
                    PACHA_LAUNCH_DEVICE_DRIVER | PACHA_FD_RIGHT_TRANSFER),
                PACHA_LAUNCH_GRANT(ready.b, SEED0ROOT_SERVICE_READY_FD,
                    PACHA_LAUNCH_SIGNAL),
                PACHA_LAUNCH_GRANT(filed_endpoint_fd, 240, PACHA_LAUNCH_CLIENT),
                PACHA_LAUNCH_GRANT(installer.b,
                    SEED0ROOT_SERVICE_INSTALLER_FD,
                    PACHA_LAUNCH_SIGNAL | PACHA_FD_RIGHT_RECV),
            };
            status = seed0root_exec_native_service(filed_endpoint_fd,
                "/srv/usbd.elf", &nvme_cfg, sizeof(nvme_cfg), grants, 4,
                0x5eed3800u + slot);
            (void)pacha_fd_close(ready.b); ready.b = -1;
            (void)pacha_fd_close(installer.b);
            if (status) {
                (void)pacha_fd_close(installer.a);
                printf("[seed0root] nvmed PCI %u:%u.%u unavailable status=%d; live shell continues\n",
                    nvme_cfg.pci_bus, nvme_cfg.pci_device,
                    nvme_cfg.pci_function, status);
                fflush(stdout);
                (void)pacha_fd_close(ready.a); ready.a = -1;
                status = 0;
                continue;
            }
            struct seed0root_installer_source *source =
                &out_live_usb_ready->installer_sources[
                    out_live_usb_ready->installer_count++];
            *source = (struct seed0root_installer_source){
                .fd = installer.a, .kind = USBD_KIND_NVME,
                .resource_id = nvme_cfg.resource_id};
            out_live_usb_ready->fds[out_live_usb_ready->count++] = ready.a;
            ready.a = -1;
            printf("[seed0root] nvmed PCI %u:%u.%u started asynchronously\n",
                nvme_cfg.pci_bus, nvme_cfg.pci_device, nvme_cfg.pci_function);
            fflush(stdout);
        }
    } else if (live_mode) {
        out_live_usb_ready->usb_count = out_live_usb_ready->count;
    }
#if defined(SEED0ROOT_USB_HID_INPUT_TEST) && SEED0ROOT_USB_HID_INPUT_TEST
    extern int seed0root_usb_input_smoke(pacha_fd_t inputd_endpoint);
    status = seed0root_usb_input_smoke(inputd_endpoint);
    if (status != 0) goto out;
#endif
    if (live_mode || interactive_console) {
        *out_live_termd_fd = termd_endpoint;
        *out_live_inputd_fd = inputd_endpoint;
        termd_endpoint = -1;
        inputd_endpoint = -1;
        printf("[seed0root] %s console services ready: termd, inputd; no gpud\n",
            live_mode ? "live" : "installed-base");
        fflush(stdout);
        goto out;
    }
    if (installed_base_mode) {
        /* The installer's Alpine base deliberately contains no desktop
         * session or GPU package.  Keep its hardware services useful, then
         * let BusyBox init own the console.  Desktop/debug roots use the
         * ordinary path below and still require their display backend. */
        printf("[seed0root] installed base services ready termd -> inputd -> usbd%s; no gpud\n",
            netd_endpoint >= 16 ? " -> netd" : " (offline)");
        fflush(stdout);
        goto out;
    }
    /* Input discovery must not be gated on DRM. A USB-only boot has no
     * legacy virtio-input device at startup, so inputd starts empty. */
    const int gpu = seed0root_find_root_device(devices, VIRTIO_VENDOR,
        GPU_LEGACY, GPU_MODERN);
    if (gpu < 0 || pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0) != 0 ||
        pacha_ipc_channel_create(&gpud_control, seed0root_channel_rights, 0) != 0) {
        status = gpu < 0 ? -19 : -5;
        goto out;
    }
    gpud_drm_endpoint = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (gpud_drm_endpoint < 16) { status = -5; goto out; }
    struct gpud_boot_config gpud_cfg;
    memset(&gpud_cfg, 0, sizeof(gpud_cfg));
    gpud_cfg.magic = GPUD_BOOT_CONFIG_MAGIC;
    gpud_cfg.size = sizeof(gpud_cfg);
    gpud_cfg.backend = GPUD_BACKEND_VIRTIO;
    memcpy(gpud_cfg.package_root, "/srv/kobox2",
        sizeof("/srv/kobox2"));
    gpud_cfg.drm_endpoint_fd = SEED0ROOT_SERVICE_ENDPOINT_FD;
    gpud_cfg.device_fd = SEED0ROOT_SERVICE_DEVICE_FD;
    gpud_cfg.filed_endpoint_fd = 240;
    gpud_cfg.control_channel_fd = SEED0ROOT_SERVICE_NETD_FD;
    gpud_cfg.ready_channel_fd = SEED0ROOT_SERVICE_READY_FD;
    const struct pacha_process_fd_grant gpud_grants[] = {
        {.source_fd=pressure_manager_export,.target_fd=PACHA_PRESSURE_EXPORT_FD,
            .rights=PACHA_FD_RIGHT_INSPECT|PACHA_FD_RIGHT_CLOSE|PACHA_FD_RIGHT_SEND|PACHA_FD_RIGHT_TRANSFER,
            .flags=PACHA_FD_FLAG_PRIVATE|PACHA_FD_FLAG_CLOEXEC},
        PACHA_LAUNCH_GRANT(devices->fds[gpu], SEED0ROOT_SERVICE_DEVICE_FD,
            PACHA_LAUNCH_DEVICE_DRIVER | PACHA_FD_RIGHT_TRANSFER),
        PACHA_LAUNCH_GRANT(gpud_drm_endpoint, SEED0ROOT_SERVICE_ENDPOINT_FD, PACHA_LAUNCH_SERVER),
        PACHA_LAUNCH_GRANT(ready.b, SEED0ROOT_SERVICE_READY_FD, PACHA_LAUNCH_SIGNAL),
        PACHA_LAUNCH_GRANT(gpud_control.b, SEED0ROOT_SERVICE_NETD_FD,
            PACHA_LAUNCH_SERVER | PACHA_FD_RIGHT_SEND),
        PACHA_LAUNCH_GRANT(filed_endpoint_fd, 240, PACHA_LAUNCH_CLIENT),
    };
    status = seed0root_exec_native_service(filed_endpoint_fd, "/srv/gpud.elf",
        &gpud_cfg, sizeof(gpud_cfg), gpud_grants, 6, 0x5eed2005u);
    (void)pacha_fd_close(ready.b); ready.b = -1;
    (void)pacha_fd_close(gpud_control.b); gpud_control.b = -1;
    if (status != 0) goto out;
    status = seed0root_register_service_endpoint(filed_endpoint_fd,
        FILED_SERVICE_GPUD_DRM, gpud_drm_endpoint, 0x5eed2006u);
    if (status != 0) goto out;
    { const pacha_fd_t ready_fd = ready.a; ready.a = -1;
      status = seed0root_wait_service_ready(ready_fd, GPUD_BOOT_READY_MAGIC, "gpud"); }
    if (status != 0) goto out;
    if (out_linux_clients != NULL)
        *out_linux_clients |= FILED_EXEC_SERVICE_GPUD_DRM;
    printf("[seed0root] rootfs services ready termd -> netd -> usbd -> inputd -> gpud\n");
    fflush(stdout);
#if defined(SEED0ROOT_NATIVE_PRIMITIVES_TEST) && SEED0ROOT_NATIVE_PRIMITIVES_TEST
    {
        const char *argv[] = { "/cmd/native_host_primitives.elf" };
        status = seed0root_run_exec_path_smoke(filed_endpoint_fd, argv[0],
            argv, 1, NULL, "native host primitives", 0);
        if (status != 0) goto out;
        const int rng = seed0root_find_root_device(devices, VIRTIO_VENDOR,
            0x1044, 0x1005);
        if (rng < 0) { status = -19; goto out; }
        const uint64_t bootstrap = 0;
        const struct pacha_process_fd_grant device_grant = PACHA_LAUNCH_GRANT(
            devices->fds[rng], 224, PACHA_LAUNCH_DEVICE_DRIVER);
        status = seed0root_exec_native_service(filed_endpoint_fd,
            "/cmd/native_device_contract.elf", &bootstrap, sizeof(bootstrap),
            &device_grant, 1, 0x5eed2010u);
        if (status != 0) goto out;
    }
#endif
#if defined(SEED0ROOT_UNIXD_CONTRACT_TEST) && SEED0ROOT_UNIXD_CONTRACT_TEST
    {
        const char *native_argv[] = { "/cmd/unix_native_contract.elf" };
        seed0root_test_native_status = seed0root_run_exec_path_smoke(filed_endpoint_fd, native_argv[0],
            native_argv, 1, "UNIXD_NATIVE_TEST=1", "unix native contract", 0);
        const int netd_process = seed0root_test_netd_process;
        struct pacha_fd_info info = {0};
        status = netd_process < 16 ? -9 : (int)pacha_syscall2(
            PACHA_PROCESS_SYSCALL_STOP, (uint64_t)netd_process, 19);
        if (!status && (pacha_fd_get_info(netd_process, &info) != 0 || info.extra != 4)) status = -5;
        printf("UNIXD_NETD_STOPPED status=%d state=%llu\n", status, (unsigned long long)info.extra);
        fflush(stdout);
    }
#endif

    *out_gpud_control_fd = gpud_control.a;
    gpud_control.a = -1;

out:
    /* The launch manager already owns the termd capability. Keep it for
     * direct supervisor registration; this control operation is not FS RPC. */
    if (!status && out_live_termd_fd && termd_endpoint >= 16) {
        *out_live_termd_fd = termd_endpoint;
        termd_endpoint = -1;
    }
    if (ready.a >= 16) (void)pacha_fd_close(ready.a);
    if (ready.b >= 16) (void)pacha_fd_close(ready.b);
    if (gpud_control.a >= 16) (void)pacha_fd_close(gpud_control.a);
    if (gpud_control.b >= 16) (void)pacha_fd_close(gpud_control.b);
    if (inputd_endpoint >= 16) (void)pacha_fd_close(inputd_endpoint);
    if (input_source_endpoint >= 16) (void)pacha_fd_close(input_source_endpoint);
    if (!status && live_mode && netd_endpoint >= 16) {
        devices->gpu_netd_endpoint = netd_endpoint;
        netd_endpoint = -1;
    }
    if (gpud_drm_endpoint >= 16) (void)pacha_fd_close(gpud_drm_endpoint);
    if (netd_endpoint >= 16) (void)pacha_fd_close(netd_endpoint);
    if (termd_endpoint >= 16) (void)pacha_fd_close(termd_endpoint);
    if ((!live_mode && !interactive_console) || status != 0)
        seed0root_close_root_devices(devices);
    return status;
}

static int seed0root_send_storage_ready(pacha_fd_t ready_channel_fd)
{
    if (ready_channel_fd < 16) {
        return -1;
    }
    struct pacha_ipc_msg msg = {
        .word0 = PACHA_ROOT_READY_MAGIC,
        .word1 = 0,
        .word2 = 0,
        .word3 = 0,
        .fds = NULL,
        .fd_count = 0,
    };
    return pacha_ipc_send(ready_channel_fd, &msg);
}

static int seed0root_start_lpr_supervisor(pacha_fd_t filed_endpoint_fd, pacha_fd_t unix_admin_fd,
    pacha_fd_t power_fd, pacha_fd_t *out_endpoint_fd)
{
    if (filed_endpoint_fd < 16 || unix_admin_fd < 16 || out_endpoint_fd == NULL) {
        return -22;
    }
    *out_endpoint_fd = -1;
    const pacha_fd_t endpoint_fd = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (endpoint_fd < 16) {
        return endpoint_fd < 0 ? endpoint_fd : -5;
    }

    struct lprs_boot_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = LPRS_BOOT_CONFIG_MAGIC;
    cfg.endpoint_fd = LPR_SUPERVISOR_ENDPOINT_FD;
    cfg.unix_admin_fd = LPRS_UNIX_ADMIN_FD;
    cfg.filed_admin_fd = LPRS_FILED_ADMIN_FD;
    cfg.power_fd = power_fd >= 16 ? LPRS_POWER_FD : 0;
    const pacha_fd_t bootstrap_fd = create_inherited_vmo_from_bytes_with_extra_rights(
        &cfg,
        sizeof(cfg),
        "lpr supervisor bootstrap fd",
        PACHA_FD_RIGHT_DUP);
    if (bootstrap_fd < 16) {
        (void)pacha_fd_close(endpoint_fd);
        return bootstrap_fd;
    }

    pacha_fd_t page_fd = -1;
    void *page = NULL;
    int status = seed0root_create_filed_page(&page_fd, &page);
    if (status != 0) {
        (void)pacha_fd_close(bootstrap_fd);
        (void)pacha_fd_close(endpoint_fd);
        return status;
    }
    filed_exec_path_t *exec = (filed_exec_path_t *)page;
    status = seed0root_exec_init(exec, 2, 0, power_fd >= 16 ? 5 : 4, "/sbin/lpr_supervisor.elf");
    if (status) {
        seed0root_destroy_exec_page(page_fd, page);
        (void)pacha_fd_close(bootstrap_fd);
        (void)pacha_fd_close(endpoint_fd);
        return status;
    }
    exec->dir_handle = 0;
    exec->flags = FILED_EXEC_INHERIT_FDS;
    exec->inherit_fd_count = 3;
    exec->fd_grants[0] = (filed_exec_fd_grant_t){
        .target = LPR_SUPERVISOR_ENDPOINT_FD, .rights = PACHA_LAUNCH_SERVER };
    exec->fd_grants[1] = (filed_exec_fd_grant_t){
        .target = LPRS_BOOT_CONFIG_FD, .rights = PACHA_LAUNCH_BLOB };
    exec->fd_grants[2] = (filed_exec_fd_grant_t){
        .target = LPRS_UNIX_ADMIN_FD, .rights = PACHA_LAUNCH_CLIENT,
        .flags = PACHA_FD_FLAG_PRIVATE };
    exec->inherit_fd_count = 4;
    exec->fd_grants[3] = (filed_exec_fd_grant_t){
        .target = LPRS_FILED_ADMIN_FD, .rights = PACHA_LAUNCH_CLIENT,
        .flags = PACHA_FD_FLAG_PRIVATE };
    if (power_fd >= 16) {
        exec->inherit_fd_count = 5;
        exec->fd_grants[4] = (filed_exec_fd_grant_t){
            .target = LPRS_POWER_FD, .rights = PACHA_LAUNCH_CLIENT,
            .flags = PACHA_FD_FLAG_PRIVATE };
    }
    exec->argc = 2;
    status = seed0root_exec_add_string(exec, &exec->argv[0], "/sbin/lpr_supervisor.elf");
    if (status != 0) {
        seed0root_destroy_exec_page(page_fd, page);
        (void)pacha_fd_close(bootstrap_fd);
        (void)pacha_fd_close(endpoint_fd);
        return status;
    }
    char boot_arg[32];
    snprintf(boot_arg, sizeof(boot_arg), "--boot-fd=%u", (unsigned)LPRS_BOOT_CONFIG_FD);
    status = seed0root_exec_add_string(exec, &exec->argv[1], boot_arg);
    if (status != 0) {
        seed0root_destroy_exec_page(page_fd, page);
        (void)pacha_fd_close(bootstrap_fd);
        (void)pacha_fd_close(endpoint_fd);
        return status;
    }

    struct pacha_ipc_fd fds[6];
    memset(fds, 0, sizeof(fds));
    fds[0].fd = (uint64_t)(uint32_t)page_fd;
    fds[0].rights =
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    fds[1].fd = (uint64_t)(uint32_t)endpoint_fd;
    fds[1].rights = exec->fd_grants[0].rights | PACHA_FD_RIGHT_TRANSFER;
    fds[2].fd = (uint64_t)(uint32_t)bootstrap_fd;
    fds[2].rights = exec->fd_grants[1].rights | PACHA_FD_RIGHT_TRANSFER;
    fds[3].fd = (uint64_t)(uint32_t)unix_admin_fd;
    fds[3].rights = exec->fd_grants[2].rights | PACHA_FD_RIGHT_TRANSFER;
    fds[4].fd = (uint64_t)(uint32_t)filed_endpoint_fd;
    fds[4].rights = exec->fd_grants[3].rights | PACHA_FD_RIGHT_TRANSFER;
    if (power_fd >= 16) {
        fds[5].fd = (uint64_t)(uint32_t)power_fd;
        fds[5].rights = exec->fd_grants[4].rights | PACHA_FD_RIGHT_TRANSFER;
    }

    struct pacha_ipc_fd reply_fds[2];
    memset(reply_fds, 0, sizeof(reply_fds));
    struct pacha_ipc_msg reply;
    status = seed0root_filed_page_call_fdv(
        filed_endpoint_fd,
        KB2_FILESYSTEM_OP_EXEC_PATH,
        0x5eed1001u,
        fds,
        power_fd >= 16 ? 6 : 5,
        0,
        &reply,
        reply_fds,
        2);
    seed0root_destroy_exec_page(page_fd, page);
    (void)pacha_fd_close(bootstrap_fd);
    if (status != 0) {
        (void)pacha_fd_close(endpoint_fd);
        return status;
    }
    if (reply.fd_count < 2 || reply_fds[0].fd < 16 || reply_fds[1].fd < 16) {
        if (reply_fds[1].fd >= 16) {
            (void)pacha_fd_close((pacha_fd_t)reply_fds[1].fd);
        }
        if (reply_fds[0].fd >= 16) {
            (void)pacha_fd_close((pacha_fd_t)reply_fds[0].fd);
        }
        (void)pacha_fd_close(endpoint_fd);
        return -5;
    }
    (void)pacha_fd_close((pacha_fd_t)reply_fds[1].fd);
    (void)pacha_fd_close((pacha_fd_t)reply_fds[0].fd);

    memset(&reply, 0, sizeof(reply));
    status = seed0root_lprs_call(
        endpoint_fd,
        LPRS_OP_HELLO,
        0x5eed1002u,
        -1,
        NULL,
        0,
        -1,
        &reply);
    if (status != 0) {
        (void)pacha_fd_close(endpoint_fd);
        return status;
    }
    printf("[seed0root] lpr supervisor started endpoint_fd=%ld\n", endpoint_fd);
    fflush(stdout);
    *out_endpoint_fd = endpoint_fd;
    return 0;
}

static int seed0root_register_termd_signal_supervisor(
    pacha_fd_t termd_endpoint_fd,
    pacha_fd_t supervisor_endpoint_fd)
{
    if (termd_endpoint_fd < 16 || supervisor_endpoint_fd < 16) {
        return -22;
    }

    struct pacha_ipc_msg reply;
    memset(&reply, 0, sizeof(reply));
    const int status = seed0root_service_call_cap(termd_endpoint_fd,
        TERMD_SERVICE_ID, TERMD_OP_SIGNAL_REGISTER_SUPERVISOR,
        0x5eed1005u, -1, NULL, 0, supervisor_endpoint_fd,
        PACHA_LAUNCH_CLIENT | PACHA_FD_RIGHT_TRANSFER, &reply, NULL);
    if (status != 0) {
        return status;
    }
    printf("[seed0root] termd signal supervisor registered result=%llu\n",
        (unsigned long long)reply.word2);
    fflush(stdout);
    return 0;
}

/* Account and capabilities are a single trusted launch specification. */
#include "linux_services.h"

static int seed0root_register_lpr_service(
    pacha_fd_t supervisor_endpoint_fd,
    const seed0root_linux_service_t *service,
    lprs_process_state_t *out_state,
    pacha_fd_t *out_bootstrap)
{
    if (supervisor_endpoint_fd < 16 || out_state == NULL || !service ||
        !service->account || !service->account[0] || strlen(service->account) >= 64 ||
        !service->argc || service->argc > 10 || !service->argv[0] ||
        (service->manifest_flags &
            ~LPR_MANIFEST_FLAG_STDIO_NOCTTY) != 0 ||
        service->inherit_count > 3) {
        return -22;
    }
    pacha_fd_t page_fd = -1;
    void *page = NULL;
    int status = seed0root_create_lprs_page(&page_fd, &page);
    if (status != 0) {
        return status;
    }
    lprs_register_exec_t *reg =
        (lprs_register_exec_t *)((uint8_t *)page + PACHA_SERVICE_HEADER_BYTES);
    memset(reg, 0, sizeof(*reg));
    snprintf(reg->account, sizeof(reg->account), "%s", service->account);
    reg->filed_rights = service->filed_rights;
    reg->credential_rights = service->credential_rights;
    snprintf(reg->state.ctty, sizeof(reg->state.ctty), "%s", service->ctty ? service->ctty : "");
    snprintf(reg->state.cwd, sizeof(reg->state.cwd), "%s", "/");
    struct pacha_ipc_msg reply;
    status = seed0root_lprs_call_cap(
        supervisor_endpoint_fd,
        LPRS_OP_PROCESS_REGISTER_EXEC,
        0x5eed1003u,
        page_fd,
        page,
        sizeof(*reg),
        -1,
        &reply, out_bootstrap);
    if (status == 0) {
        memcpy(out_state, &reg->state, sizeof(*out_state));
    }
    seed0root_destroy_lprs_page(page_fd, page);
    return status;
}

static void seed0root_cancel_lpr_exec(
    pacha_fd_t supervisor_endpoint_fd,
    uint64_t token)
{
    pacha_fd_t page_fd = -1;
    void *page = NULL;
    if (supervisor_endpoint_fd < 16 || token == 0 ||
        seed0root_create_lprs_page(&page_fd, &page) != 0)
    {
        return;
    }
    lprs_token_request_t *request =
        (lprs_token_request_t *)((uint8_t *)page + PACHA_SERVICE_HEADER_BYTES);
    memset(request, 0, sizeof(*request));
    request->token = token;
    struct pacha_ipc_msg reply;
    (void)seed0root_lprs_call(
        supervisor_endpoint_fd,
        LPRS_OP_PROCESS_EXEC_COMMIT_CANCEL,
        0x5eed1006u,
        page_fd,
        page,
        sizeof(*request),
        -1,
        &reply);
    seed0root_destroy_lprs_page(page_fd, page);
}

static int seed0root_spawn_registered_lpr_service(
    pacha_fd_t filed_endpoint_fd,
    pacha_fd_t supervisor_endpoint_fd,
    const seed0root_linux_service_t *service,
    const lprs_process_state_t *registered,
    pacha_fd_t bootstrap_fd,
    pacha_fd_t *out_process_fd)
{
    const char *const *argv = service->argv;
    if (filed_endpoint_fd < 16 || supervisor_endpoint_fd < 16) {
        return -22;
    }
    const lprs_process_state_t init_state = *registered;
    int status;

    lpr_manifest_layout_t manifest_layout;
    memset(&manifest_layout, 0, sizeof(manifest_layout));
    status = lpr_manifest_layout(0, 0, 0, 0, 0, &manifest_layout);
    if (status != 0) {
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return -22;
    }
    uint64_t manifest_map_bytes = 0;
    if (align_up(manifest_layout.byte_size, &manifest_map_bytes) != 0) {
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return -22;
    }
    const uint64_t manifest_rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_DUP |
        PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_SET_FLAGS |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    pacha_fd_t manifest_fd = pacha_vmo_create(manifest_map_bytes, manifest_rights, 0);
    if (manifest_fd < 16) {
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return manifest_fd < 0 ? manifest_fd : -12;
    }
    lpr_manifest_t *manifest = pacha_mmap(
        manifest_fd,
        manifest_map_bytes,
        PACHA_PROT_READ | PACHA_PROT_WRITE,
        PACHA_MMAP_SHARED,
        0);
    if (manifest == NULL) {
        (void)pacha_fd_close(manifest_fd);
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return -12;
    }
    status = lpr_manifest_begin(
        manifest,
        manifest_map_bytes,
        &manifest_layout,
        0,
        0,
        0,
        0,
        0,
        0);
    if (status != 0) {
        seed0root_destroy_wire_page(manifest_map_bytes, manifest_fd, manifest);
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return -22;
    }
    manifest->transaction_id = init_state.token;
    manifest->generation = init_state.generation;
    manifest->flags = LPR_MANIFEST_FLAG_DEFAULT_STDIO |
        LPR_MANIFEST_FLAG_SUPERVISOR | service->manifest_flags;
    manifest->linux_pid = init_state.pid;
    manifest->linux_ppid = init_state.ppid;
    manifest->linux_sid = init_state.sid;
    manifest->linux_pgrp = init_state.pgrp;
    manifest->linux_next_pid = 0;
    manifest->cwd_handle = init_state.cwd_handle;
    manifest->supervisor_token = init_state.token;
    manifest->supervisor_bootstrap_fd = LPR_SUPERVISOR_ENDPOINT_FD;
    manifest->owner_generation = init_state.generation;
    snprintf(manifest->ctty, sizeof(manifest->ctty), "%s", init_state.ctty);
    if (lpr_manifest_seal(manifest, manifest_map_bytes) != 0) {
        seed0root_destroy_wire_page(manifest_map_bytes, manifest_fd, manifest);
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return -22;
    }

    pacha_fd_t page_fd = -1;
    void *page = NULL;
    status = seed0root_create_filed_page(&page_fd, &page);
    if (status != 0) {
        seed0root_destroy_wire_page(manifest_map_bytes, manifest_fd, manifest);
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return status;
    }
    filed_exec_path_t *exec = (filed_exec_path_t *)page;
    status = seed0root_exec_init(exec, service->argc, 0, 1 + service->inherit_count, argv[0]);
    if (status) {
        seed0root_destroy_exec_page(page_fd, page);
        seed0root_destroy_wire_page(manifest_map_bytes, manifest_fd, manifest);
        seed0root_cancel_lpr_exec(supervisor_endpoint_fd, init_state.token);
        return status;
    }
    exec->dir_handle = 0;
    exec->flags =
        FILED_EXEC_LINUX_LPR |
        FILED_EXEC_BOOTSTRAP_FD |
        FILED_EXEC_INHERIT_FDS |
        FILED_EXEC_TRANSFER_PROCESS_FD |
        FILED_EXEC_DEFER_START | service->clients;
    exec->inherit_fd_count = 1 + service->inherit_count;
    exec->fd_grants[0] = (filed_exec_fd_grant_t){
        .target = LPR_SUPERVISOR_ENDPOINT_FD,
        .rights = PACHA_LAUNCH_CLIENT | PACHA_FD_RIGHT_DUP |
            PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SET_FLAGS };
    for (unsigned i = 0; i < service->inherit_count; ++i) {
        if (service->inherit[i].source_fd < 16 ||
            service->inherit[i].target_fd < 16 ||
            service->inherit[i].target_fd >= PACHA_THREAD_SELF_FD) {
            seed0root_destroy_exec_page(page_fd, page);
            seed0root_destroy_wire_page(manifest_map_bytes, manifest_fd, manifest);
            seed0root_cancel_lpr_exec(supervisor_endpoint_fd, init_state.token);
            return -22;
        }
        exec->fd_grants[1 + i] = (filed_exec_fd_grant_t){
            .target = service->inherit[i].target_fd,
            .rights = service->inherit[i].rights,
            .flags = service->inherit[i].flags,
        };
    }
    exec->argc = service->argc;
    exec->envc = 0;
    for (uint64_t i = 0; i < exec->argc; i++) {
        status = seed0root_exec_add_string(exec, &exec->argv[i], argv[i]);
        if (status != 0) {
            seed0root_destroy_exec_page(page_fd, page);
            seed0root_destroy_wire_page(manifest_map_bytes, manifest_fd, manifest);
            seed0root_cancel_lpr_exec(
                supervisor_endpoint_fd, init_state.token);
            return status;
        }
    }
    struct pacha_ipc_fd fds[6];
    memset(fds, 0, sizeof(fds));
    fds[0].fd = (uint64_t)(uint32_t)page_fd;
    fds[0].rights =
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    fds[1].fd = (uint64_t)(uint32_t)bootstrap_fd;
    fds[1].rights = exec->fd_grants[0].rights | PACHA_FD_RIGHT_TRANSFER;
    for (unsigned i = 0; i < service->inherit_count; ++i) {
        fds[2 + i].fd = (uint64_t)(uint32_t)service->inherit[i].source_fd;
        fds[2 + i].rights = service->inherit[i].rights |
            PACHA_FD_RIGHT_TRANSFER;
    }
    const unsigned manifest_index = 2 + service->inherit_count;
    fds[manifest_index].fd = (uint64_t)(uint32_t)manifest_fd;
    fds[manifest_index].rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_DUP |
        PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_SET_FLAGS |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_MAP_READ;

    struct pacha_ipc_fd reply_fds[2];
    memset(reply_fds, 0, sizeof(reply_fds));
    struct pacha_ipc_msg reply;
    status = seed0root_filed_page_call_fdv(
        filed_endpoint_fd,
        KB2_FILESYSTEM_OP_EXEC_PATH,
        0x5eed0ba5u,
        fds,
        manifest_index + 1,
        0,
        &reply,
        reply_fds,
        2);
    seed0root_destroy_exec_page(page_fd, page);
    seed0root_destroy_wire_page(manifest_map_bytes, manifest_fd, manifest);
    if (status != 0) {
        fprintf(stderr, "[seed0root] Linux service exec failed status=%d\n", status);
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return status;
    }
    if (reply.fd_count < 2 || reply_fds[0].fd < 16 || reply_fds[1].fd < 16) {
        if (reply_fds[1].fd >= 16) {
            (void)pacha_fd_close((pacha_fd_t)reply_fds[1].fd);
        }
        if (reply_fds[0].fd >= 16) {
            (void)pacha_syscall2(
                PACHA_PROCESS_SYSCALL_KILL, reply_fds[0].fd, 1);
            (void)pacha_fd_close((pacha_fd_t)reply_fds[0].fd);
        }
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return -5;
    }
    memset(&reply, 0, sizeof(reply));
    pacha_fd_t lprs_page_fd = -1;
    void *lprs_page = NULL;
    status = seed0root_create_lprs_page(&lprs_page_fd, &lprs_page);
    if (status != 0) {
        (void)pacha_fd_close((pacha_fd_t)reply_fds[1].fd);
        (void)pacha_syscall2(PACHA_PROCESS_SYSCALL_KILL, reply_fds[0].fd, 1);
        (void)pacha_fd_close((pacha_fd_t)reply_fds[0].fd);
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return status;
    }
    lprs_token_request_t *token_req =
        (lprs_token_request_t *)((uint8_t *)lprs_page + PACHA_SERVICE_HEADER_BYTES);
    memset(token_req, 0, sizeof(*token_req));
    token_req->token = init_state.token;
    status = seed0root_lprs_call(
        supervisor_endpoint_fd,
        LPRS_OP_PROCESS_EXEC_COMMIT_BEGIN,
        0x5eed1004u,
        lprs_page_fd,
        lprs_page,
        sizeof(*token_req),
        (pacha_fd_t)reply_fds[0].fd,
        &reply);
    seed0root_destroy_lprs_page(lprs_page_fd, lprs_page);
    if (status != 0) {
        (void)pacha_fd_close((pacha_fd_t)reply_fds[1].fd);
        (void)pacha_syscall2(PACHA_PROCESS_SYSCALL_KILL, reply_fds[0].fd, 1);
        (void)pacha_fd_close((pacha_fd_t)reply_fds[0].fd);
        fprintf(stderr,
            "[seed0root] Linux service transaction begin failed status=%d\n",
            status);
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        return status;
    }
    const int start_status = pacha_thread_start((pacha_fd_t)reply_fds[1].fd);
    (void)pacha_fd_close((pacha_fd_t)reply_fds[1].fd);
    if (start_status != 0) {
        seed0root_cancel_lpr_exec(
            supervisor_endpoint_fd, init_state.token);
        (void)pacha_syscall2(PACHA_PROCESS_SYSCALL_KILL, reply_fds[0].fd, 1);
        (void)pacha_fd_close((pacha_fd_t)reply_fds[0].fd);
        fprintf(stderr,
            "[seed0root] Linux service thread start failed status=%d\n",
            start_status);
        return start_status;
    }
    if (out_process_fd) {
        *out_process_fd = (pacha_fd_t)reply_fds[0].fd;
        reply_fds[0].fd = 0;
    }
    if (reply_fds[0].fd >= 16)
        (void)pacha_fd_close((pacha_fd_t)reply_fds[0].fd);
    return 0;
}

static int seed0root_spawn_lpr_services(pacha_fd_t filed_endpoint_fd,
    pacha_fd_t supervisor_endpoint_fd, int installed_base_mode, int start_niri, int console_login,
    const char *console_ctty, uint64_t available_clients)
{
    const unsigned service_count = installed_base_mode ? (start_niri ? 3u : 1u) :
        (unsigned)(sizeof(seed0root_linux_services) /
            sizeof(seed0root_linux_services[0]));
    for (unsigned i = 0; i < service_count; i++) {
        seed0root_linux_service_t selected;
        const int installed_polkit = installed_base_mode && i == 2;
        if (installed_base_mode && i == 1 && console_login) {
            /* login and the graphical greeter authenticate before changing
             * identity. Keep credential delegation off general-purpose init. */
            selected = (seed0root_linux_service_t){
                .account = "root", .filed_rights = SEED0ROOT_FILE_NAMESPACE,
                .credential_rights = LPRS_CREDENTIAL_SETUID | LPRS_CREDENTIAL_SETGID,
                .argc = 2, .argv = {"/bin/sh", "/usr/local/libexec/pacha-console-service"},
            };
        } else if (installed_base_mode && i == 1) {
            selected = (seed0root_linux_service_t){
                .account = "user", .filed_rights = SEED0ROOT_FILE_NAMESPACE,
                .manifest_flags = LPR_MANIFEST_FLAG_STDIO_NOCTTY,
                .argc = 2, .argv = {"/bin/sh", "/opt/pacha/niri/boot-user"},
            };
        } else if (installed_polkit) {
            /* Installed init has no credential-changing authority. Launch
             * polkit under its own identity while init brings up the bus. */
            selected = seed0root_linux_services[SEED0ROOT_SERVICE_POLKIT];
        } else {
            selected = seed0root_linux_services[i];
        }
        if (installed_polkit) {
            /* Keep only the declared service endpoints for polkitd. */
            selected.clients &= available_clients;
        } else if (installed_base_mode) {
            /* A base installation is valid without Ethernet.  Request only
             * endpoints that root-service startup actually registered;
             * filed deliberately rejects a missing capability with
             * ENOTCONN instead of inventing a dummy network service.
             * Include an available DRM client for the local shell too;
             * granting it only to SSH makes local Xorg unable to open card0. */
            selected.clients = available_clients &
                (FILED_EXEC_SERVICE_NETD | FILED_EXEC_SERVICE_TERMD |
                 FILED_EXEC_SERVICE_INPUTD | FILED_EXEC_SERVICE_GPUD_DRM);
        }
        if (console_ctty != NULL && console_ctty[0] != '\0')
            selected.ctty = console_ctty;
        const seed0root_linux_service_t *service = &selected;
        lprs_process_state_t state = {0};
        pacha_fd_t bootstrap_fd = -1;
        int status = seed0root_register_lpr_service(supervisor_endpoint_fd, service, &state, &bootstrap_fd);
        if (status == 0 && (!state.token || !state.generation || !state.pid || bootstrap_fd < 16)) status = -5;
        if (status == 0) status = seed0root_spawn_registered_lpr_service(
            filed_endpoint_fd, supervisor_endpoint_fd, service, &state,
            bootstrap_fd, NULL);
        else if (state.token) seed0root_cancel_lpr_exec(supervisor_endpoint_fd, state.token);
        if (bootstrap_fd >= 16) (void)pacha_fd_close(bootstrap_fd);
        if (status) {
            /* A missing power-service package must not prevent desktop login
             * or the later SSH bootstrap on the installed image. */
            if (!installed_polkit) return status;
            fprintf(stderr, "[seed0root] installed polkit launch failed status=%d\n", status);
        }
    }
    return 0;
}

struct seed0root_live_ssh {
    struct seed0root_live_usb_ready *devices;
    pacha_fd_t filed_fd;
    pacha_fd_t supervisor_fd;
    int enabled;
    int gpu_client;
    int input_client;
    int launched;
};

static void seed0root_poll_live_ssh(void *context)
{
    struct seed0root_live_ssh *ssh = context;
    seed0root_poll_live_usb_ready(ssh->devices);
    if (!ssh->enabled || ssh->launched ||
        ssh->devices->net_state != 2 || !ssh->devices->net_ipv4_ready)
        return;

    ssh->launched = 1;
    const seed0root_linux_service_t service = {
        .account = "root",
        .filed_rights = SEED0ROOT_FILE_NAMESPACE,
        /* Dropbear performs setgid/initgroups/setuid after authentication.
         * Keep this identity authority on the daemon, never on live ash. */
        .credential_rights = LPRS_CREDENTIAL_SETUID | LPRS_CREDENTIAL_SETGID,
        .clients = FILED_EXEC_SERVICE_NETD | FILED_EXEC_SERVICE_TERMD |
            (ssh->input_client ? FILED_EXEC_SERVICE_INPUTD : 0) |
            (ssh->gpu_client ? FILED_EXEC_SERVICE_GPUD_DRM : 0),
        .argc = 2,
        .argv = {"/usr/sbin/dropbear", "-FsjkmR"},
    };
    lprs_process_state_t state = {0};
    pacha_fd_t bootstrap_fd = -1;
    int status = seed0root_register_lpr_service(ssh->supervisor_fd,
        &service, &state, &bootstrap_fd);
    if (status == 0) status = seed0root_spawn_registered_lpr_service(
        ssh->filed_fd, ssh->supervisor_fd, &service, &state, bootstrap_fd,
        NULL);
    else if (state.token) seed0root_cancel_lpr_exec(ssh->supervisor_fd, state.token);
    if (bootstrap_fd >= 16) (void)pacha_fd_close(bootstrap_fd);
    printf("[seed0root] live SSH %s status=%d (public key only)\n",
        status == 0 ? "launched" : "launch failed", status);
    fflush(stdout);
}

static int seed0root_launch_installer_runner(
    pacha_fd_t filed_fd, pacha_fd_t supervisor_fd, const char *ctty,
    const struct pacha_installer_runner_plan *plan,
    const struct pacha_ipc_fd ports[3], struct live_console *console, struct seed0root_live_ssh *live_ssh)
{
    if (!plan || plan->magic != PACHA_INSTALLER_MSG_PLAN ||
        plan->size != sizeof(*plan) || !ports ||
        ports[0].fd < 16 || ports[1].fd < 16 || ports[2].fd < 16)
        return -22;
    if (!pacha_installer_runner_flags_valid(plan->flags) ||
        !plan->media_bytes || plan->media_esp_offset >= plan->media_bytes ||
        plan->media_data_offset >= plan->media_bytes)
        return -22;
    if (!pacha_installer_runner_read_only(plan->flags) &&
        (!plan->target_bytes || !plan->esp_bytes || !plan->root_bytes ||
         plan->esp_offset > plan->target_bytes ||
         plan->esp_bytes > plan->target_bytes - plan->esp_offset ||
         plan->root_offset > plan->target_bytes ||
         plan->root_bytes > plan->target_bytes - plan->root_offset))
        return -22;
    if (pacha_installer_runner_read_only(plan->flags) &&
        (plan->target_bytes || plan->esp_offset || plan->esp_bytes ||
         plan->root_offset || plan->root_bytes)) return -22;

    char flags[24], esp_offset[32], esp_bytes[32], root_bytes[32];
    char media_esp[32], media_data[32];
    snprintf(flags, sizeof(flags), "%u", plan->flags);
    snprintf(esp_offset, sizeof(esp_offset), "%llu",
        (unsigned long long)plan->esp_offset);
    snprintf(esp_bytes, sizeof(esp_bytes), "%llu",
        (unsigned long long)plan->esp_bytes);
    snprintf(root_bytes, sizeof(root_bytes), "%llu",
        (unsigned long long)plan->root_bytes);
    snprintf(media_esp, sizeof(media_esp), "%llu",
        (unsigned long long)plan->media_esp_offset);
    snprintf(media_data, sizeof(media_data), "%llu",
        (unsigned long long)plan->media_data_offset);
    const uint64_t port_rights = PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_SEND | PACHA_FD_RIGHT_RECV |
        PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL;
    const seed0root_linux_service_t service = {
        .account = "root",
        .filed_rights = SEED0ROOT_FILE_NAMESPACE,
        .clients = FILED_EXEC_SERVICE_TERMD,
        .ctty = ctty,
        .argc = 8,
        .argv = {"/bin/ash", "/sbin/pacha-install-runner", flags,
            esp_offset, esp_bytes, root_bytes, media_esp, media_data},
        .inherit_count = 3,
        .inherit = {
            {.source_fd = (pacha_fd_t)ports[0].fd,
             .target_fd = LPR_INSTALL_DISK_ENDPOINT_FD,
             /* The unmodified filesystem tools are children of ash.  Keep
              * each attenuated disk port in that process tree; PRIVATE would
              * drop it at fork and make /dev/pacha/install-* disappear. */
             .rights = port_rights, .flags = PACHA_FD_FLAG_INHERIT},
            {.source_fd = (pacha_fd_t)ports[1].fd,
             .target_fd = LPR_INSTALL_MEDIA_ENDPOINT_FD,
             .rights = port_rights, .flags = PACHA_FD_FLAG_INHERIT},
            {.source_fd = (pacha_fd_t)ports[2].fd,
             .target_fd = LPR_INSTALL_ROOT_ENDPOINT_FD,
             .rights = port_rights, .flags = PACHA_FD_FLAG_INHERIT},
        },
    };
    lprs_process_state_t state = {0};
    pacha_fd_t bootstrap_fd = -1, process_fd = -1;
    int status = seed0root_register_lpr_service(supervisor_fd, &service,
        &state, &bootstrap_fd);
    if (!status && (!state.token || !state.generation || !state.pid ||
            bootstrap_fd < 16)) status = -5;
    if (!status) status = seed0root_spawn_registered_lpr_service(
        filed_fd, supervisor_fd, &service, &state, bootstrap_fd,
        &process_fd);
    else if (state.token) seed0root_cancel_lpr_exec(supervisor_fd, state.token);
    if (bootstrap_fd >= 16) (void)pacha_fd_close(bootstrap_fd);
    if (!status) status = seed0root_wait_process_with_console(process_fd,
        "installer filesystem runner", NULL, console, live_ssh);
    if (process_fd >= 16) (void)pacha_fd_close(process_fd);
    return status;
}

static int seed0root_run_live_installer(pacha_fd_t filed_fd, pacha_fd_t supervisor_fd,
    pacha_fd_t termd_fd, const char *ctty, struct seed0root_live_usb_ready *devices,
    struct live_console *console, struct seed0root_live_ssh *live_ssh,
    uint64_t *out_result)
{
    if (out_result) *out_result=0;
    if (filed_fd < 16 || supervisor_fd < 16 || termd_fd < 16 || !ctty ||
        !devices || !console || !devices->installer_count ||
        devices->installer_count > PACHA_INSTALLER_MAX_SOURCES)
        return -22;
    unsigned pts_index = 0;
    static const char pts_prefix[] = "/dev/pts/";
    if (strncmp(ctty, pts_prefix, sizeof(pts_prefix) - 1) != 0 ||
        !ctty[sizeof(pts_prefix) - 1]) return -22;
    for (const char *p = ctty + sizeof(pts_prefix) - 1; *p; ++p) {
        if (*p < '0' || *p > '9' || pts_index > 1000000u) return -22;
        pts_index = pts_index * 10u + (unsigned)(*p - '0');
    }

    struct pacha_ipc_channel_pair ready = {.a = -1, .b = -1};
    struct pacha_ipc_channel_pair control = {.a = -1, .b = -1};
    int status = pacha_ipc_channel_create(&ready,
        seed0root_channel_rights, 0);
    if (!status) status = pacha_ipc_channel_create(&control,
        seed0root_channel_rights, 0);
    if (status) goto out;

    struct pacha_installer_bootstrap boot = {
        .magic = PACHA_INSTALLER_BOOT_MAGIC,
        .size = sizeof(struct pacha_installer_bootstrap),
        .source_count = (uint32_t)devices->installer_count,
        .pts_index = pts_index,
        .termd_fd = PACHA_INSTALLER_TERMD_FD,
        .ready_fd = PACHA_INSTALLER_READY_FD,
        .control_fd = PACHA_INSTALLER_CONTROL_FD,
    };
    struct pacha_process_fd_grant grants[3 + PACHA_INSTALLER_MAX_SOURCES];
    uint64_t grant_count = 0;
    grants[grant_count++] = (struct pacha_process_fd_grant)
        PACHA_LAUNCH_GRANT(termd_fd, PACHA_INSTALLER_TERMD_FD,
            PACHA_LAUNCH_CLIENT);
    grants[grant_count++] = (struct pacha_process_fd_grant)
        PACHA_LAUNCH_GRANT(ready.b, PACHA_INSTALLER_READY_FD,
            PACHA_LAUNCH_SIGNAL);
    grants[grant_count++] = (struct pacha_process_fd_grant)
        PACHA_LAUNCH_GRANT(control.b, PACHA_INSTALLER_CONTROL_FD,
            seed0root_channel_rights);
    for (size_t i = 0; i < devices->installer_count; ++i) {
        const uint32_t target = PACHA_INSTALLER_SOURCE_FD_BASE + (uint32_t)i;
        boot.sources[i] = (struct pacha_installer_source_boot){
            .fd = target,
            .resource_id = devices->installer_sources[i].resource_id,
            .kind = devices->installer_sources[i].kind,
        };
        grants[grant_count++] = (struct pacha_process_fd_grant)
            PACHA_LAUNCH_GRANT(devices->installer_sources[i].fd, target,
                seed0root_channel_rights);
    }
    status = seed0root_exec_native_service(filed_fd, "/srv/installerd.elf",
        &boot, sizeof(boot), grants, grant_count, 0x5eed4900u);
    (void)pacha_fd_close(ready.b); ready.b = -1;
    (void)pacha_fd_close(control.b); control.b = -1;
    if (status) goto out;

    for (;;) {
        if (live_ssh != NULL) seed0root_poll_live_ssh(live_ssh);
        status = live_console_step(console);
        if (status) break;
        struct pacha_pollfd events[2] = {
            {.fd = ready.a, .events = PACHA_FD_EVENT_READABLE |
                PACHA_FD_EVENT_HANGUP},
            {.fd = control.a, .events = PACHA_FD_EVENT_READABLE |
                PACHA_FD_EVENT_HANGUP},
        };
        const long polled = pacha_fd_wait_many(events, 2, 20);
        if (polled == PACHA_ERR_NOT_READY) continue;
        if (polled <= 0) { status = -5; break; }
        if (events[0].revents) {
            struct pacha_ipc_msg done = {0};
            /* A peer may send its final result and close immediately.  The
             * channel then reports READABLE|HANGUP together; consume the
             * queued result before treating a bare hangup as failure. */
            if (!(events[0].revents & PACHA_FD_EVENT_READABLE) ||
                pacha_ipc_recv(ready.a, &done) || done.fd_count ||
                done.word0 != PACHA_INSTALLER_MSG_COMPLETE) status = -5;
            else {
                status = (int)(int64_t)done.word2;
                if (out_result) *out_result=done.word1;
            }
            break;
        }
        if (events[1].revents) {
            struct pacha_ipc_fd received[4] = {0};
            struct pacha_ipc_msg request = {
                .fds = received, .fd_capacity = 4};
            int runner_status = 0;
            if (!(events[1].revents & PACHA_FD_EVENT_READABLE) ||
                pacha_ipc_recv(control.a, &request) ||
                request.word0 != PACHA_INSTALLER_MSG_PLAN ||
                !request.word1 || request.fd_count != 4)
                runner_status = -22;
            struct pacha_installer_runner_plan plan = {0};
            void *mapped = NULL;
            if (!runner_status) {
                struct pacha_fd_info info = {0};
                if (received[0].fd < 16 ||
                    pacha_fd_get_info((pacha_fd_t)received[0].fd, &info) ||
                    info.kind != PACHA_FD_KIND_VMO || info.size < 4096)
                    runner_status = -22;
                else mapped = pacha_mmap((pacha_fd_t)received[0].fd, 4096,
                    PACHA_PROT_READ, PACHA_MMAP_SHARED, 0);
                if (!runner_status && !mapped) runner_status = -12;
                if (!runner_status) memcpy(&plan, mapped, sizeof(plan));
            }
            if (!runner_status) runner_status = seed0root_launch_installer_runner(
                filed_fd, supervisor_fd, ctty, &plan, &received[1], console, live_ssh);
            if (mapped) (void)pacha_munmap(mapped, 4096);
            for (uint32_t i = 0; i < request.fd_count; ++i)
                if (received[i].fd >= 16)
                    (void)pacha_fd_close((pacha_fd_t)received[i].fd);
            const struct pacha_ipc_msg reply = {
                .word0 = PACHA_INSTALLER_MSG_RUNNER_DONE,
                .word1 = request.word1,
                .word2 = (uint64_t)(int64_t)runner_status};
            if (pacha_ipc_send(control.a, &reply)) { status = -5; break; }
        }
    }
out:
    if (ready.a >= 16) (void)pacha_fd_close(ready.a);
    if (ready.b >= 16) (void)pacha_fd_close(ready.b);
    if (control.a >= 16) (void)pacha_fd_close(control.a);
    if (control.b >= 16) (void)pacha_fd_close(control.b);
    return status;
}

static int seed0root_wait_installer_sources(
    struct seed0root_live_usb_ready *devices)
{
    const uint64_t rights = PACHA_FD_RIGHT_READ | PACHA_FD_RIGHT_WAIT |
        PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_CLOSE;
    pacha_fd_t timer = pacha_timerfd_create(UINT64_C(100000000),
        UINT64_C(100000000), rights, 0);
    if (timer < 16) return -5;
    int status = -110;
    for (unsigned attempt = 0; attempt < 300; ++attempt) {
        seed0root_poll_live_usb_ready(devices);
        size_t pending = 0;
        for (size_t i = 0; i < devices->count; ++i)
            pending += devices->fds[i] >= 16;
        if (!pending) { status = 0; break; }
        struct pacha_pollfd tick = {.fd = timer,
            .events = PACHA_FD_EVENT_READABLE};
        uint64_t expirations = 0;
        if (pacha_fd_wait_many(&tick, 1, PACHA_FD_WAIT_FOREVER) != 1 ||
            pacha_fd_read(timer, &expirations, sizeof(expirations)) !=
                (long)sizeof(expirations)) { status = -5; break; }
    }
    (void)pacha_fd_close(timer);
    return status;
}

struct seed0root_live_runtime {
    struct seed0root_live_ssh *ssh;
    struct live_console *console;
    pacha_fd_t gpu_control_fd;
};

static void seed0root_poll_live_runtime(void *context)
{
    struct seed0root_live_runtime *runtime = context;
    seed0root_poll_live_ssh(runtime->ssh);
    if (runtime->gpu_control_fd < 16) return;
    struct pacha_pollfd event = {.fd = runtime->gpu_control_fd,
        .events = PACHA_FD_EVENT_READABLE};
    if (pacha_fd_poll(&event, 1) != 1 ||
        !(event.revents & PACHA_FD_EVENT_READABLE)) return;
    struct pacha_ipc_fd fds[PACHA_IPC_MAX_TRANSFER_FDS];
    struct pacha_ipc_msg request = {.fds = fds,
        .fd_capacity = PACHA_IPC_MAX_TRANSFER_FDS};
    if (pacha_ipc_recv(runtime->gpu_control_fd, &request) != 0) return;
    const int valid = request.word0 == GPUD_CONTROL_DISPLAY_RELEASE_MAGIC &&
        !request.word1 && !request.word2 && !request.word3 &&
        !request.fd_count;
    for (size_t i = 0; i < request.fd_count; ++i)
        (void)pacha_fd_close((pacha_fd_t)fds[i].fd);
    const int status = valid ? live_console_release_framebuffer(runtime->console) : -22;
    const struct pacha_ipc_msg reply = {
        .word0 = GPUD_CONTROL_DISPLAY_RELEASED_MAGIC,
        .word1 = (uint64_t)(int64_t)status,
    };
    (void)pacha_ipc_send(runtime->gpu_control_fd, &reply);
    printf("[seed0root] GOP framebuffer handoff status=%d\n", status);
    fflush(stdout);
}

static int launch_filed_with_path(const storage_seed0root_bootstrap_t *bootstrap,
    const struct pacha_ipc_channel_pair *unix_path)
{
    if (bootstrap->magic != STORAGE_SEED0ROOT_BOOTSTRAP_MAGIC ||
        bootstrap->filed_image_fd < 16 ||
        bootstrap->filed_image_size == 0 ||
        bootstrap->device_fd < 16 ||
        bootstrap->ready_channel_fd < 16 ||
        bootstrap->service_ready_channel_fd < 16 ||
        bootstrap->power_channel_fd < 16 ||
        bootstrap->bootfs_fd < 16 || bootstrap->bootfs_size < 104 ||
        !storage_root_uuid_valid(bootstrap->root_partuuid) ||
        !storage_root_uuid_valid(bootstrap->root_uuid) ||
        !storage_root_fstype_valid(bootstrap->root_fstype)) {
        fprintf(stderr,
            "[seed0root] bootstrap unavailable magic=0x%llx device_fd=%llu ready_fd=%llu service_ready_fd=%llu filed_fd=%llu size=%llu bootfs_fd=%llu\n",
            (unsigned long long)bootstrap->magic,
            (unsigned long long)bootstrap->device_fd,
            (unsigned long long)bootstrap->ready_channel_fd,
            (unsigned long long)bootstrap->service_ready_channel_fd,
            (unsigned long long)bootstrap->filed_image_fd,
            (unsigned long long)bootstrap->filed_image_size,
            (unsigned long long)bootstrap->bootfs_fd);
        return -1;
    }

    uint64_t filed_map_size = 0;
    if (align_up(bootstrap->filed_image_size, &filed_map_size) != 0) {
        return -1;
    }
    printf("[seed0root] filed image mmap begin fd=%llu size=%llu map=%llu\n",
        (unsigned long long)bootstrap->filed_image_fd,
        (unsigned long long)bootstrap->filed_image_size,
        (unsigned long long)filed_map_size);
    fflush(stdout);
    unsigned char *image = pacha_mmap(
        (pacha_fd_t)bootstrap->filed_image_fd,
        filed_map_size,
        PACHA_PROT_READ,
        PACHA_MMAP_SHARED,
        0);
    printf("[seed0root] filed image mmap returned ptr=%p\n", (void *)image);
    fflush(stdout);
    if (image == NULL) {
        fprintf(stderr, "[seed0root] filed image mmap failed fd=%llu\n",
            (unsigned long long)bootstrap->filed_image_fd);
        return -1;
    }
    printf("[seed0root] filed image ready\n");
    fflush(stdout);
    const pacha_fd_t filed_endpoint_fd =
        pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
    if (filed_endpoint_fd < 16) {
        fprintf(stderr,
            "[seed0root] filed endpoint create failed status=%ld\n",
            filed_endpoint_fd);
        (void)pacha_munmap(image, filed_map_size);
        return filed_endpoint_fd < 0 ? filed_endpoint_fd : -2;
    }
    const long filed_client_dup =
        pacha_fd_fcntl(filed_endpoint_fd, PACHA_FD_FCNTL_DUP, 16,
            PACHA_LAUNCH_CLIENT | PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SET_FLAGS);
    if (filed_client_dup < 16) {
        fprintf(stderr,
            "[seed0root] filed endpoint dup failed status=%ld endpoint_fd=%ld\n",
            filed_client_dup,
            filed_endpoint_fd);
        (void)pacha_fd_close(filed_endpoint_fd);
        (void)pacha_munmap(image, filed_map_size);
        return filed_client_dup < 0 ? (int)filed_client_dup : -2;
    }
    const pacha_fd_t filed_client_fd = (int)filed_client_dup;
    printf("[seed0root] filed endpoint ready\n");
    fflush(stdout);
    printf("[seed0root] filed device fd ready\n");
    fflush(stdout);
    storage_filed_bootstrap_t filed_bootstrap;
    int status = prepare_filed_storage_bootstrap(bootstrap, filed_endpoint_fd, &filed_bootstrap);
    if (status != 0) {
        (void)pacha_fd_close(filed_client_fd);
        (void)pacha_fd_close(filed_endpoint_fd);
        (void)pacha_munmap(image, filed_map_size);
        fprintf(stderr, "[seed0root] filed bootstrap package failed status=%d\n", status);
        return status;
    }
    printf("[seed0root] filed bootstrap ready\n");
    filed_bootstrap.unix_path_fd = (uint64_t)unix_path->a;
    fflush(stdout);
    const pacha_fd_t bootstrap_fd = create_inherited_vmo_from_bytes(&filed_bootstrap, sizeof(filed_bootstrap), "filed bootstrap fd");
    if (bootstrap_fd < 16) {
        (void)pacha_fd_close(filed_client_fd);
        (void)pacha_fd_close(filed_endpoint_fd);
        (void)pacha_munmap(image, filed_map_size);
        fprintf(stderr, "[seed0root] filed bootstrap fd create failed status=%ld\n", bootstrap_fd);
        return bootstrap_fd;
    }
    printf("[seed0root] filed bootstrap fd=%ld\n", bootstrap_fd);
    fflush(stdout);
    struct seed0root_loaded_process loaded;
    struct pacha_ipc_channel_pair pressure_export = {.a=-1, .b=-1};
    status = pacha_ipc_channel_create(&pressure_export,
        PACHA_PRESSURE_RIGHTS | PACHA_FD_RIGHT_TRANSFER, 0);
    if (status) return status;
    storage_pressure_export = pressure_export.a;
    struct pacha_process_fd_grant grants[8] = {
        {.source_fd=pressure_export.b, .target_fd=PACHA_PRESSURE_EXPORT_FD,
            .rights=PACHA_PRESSURE_RIGHTS | PACHA_FD_RIGHT_TRANSFER,
            .flags=PACHA_FD_FLAG_PRIVATE | PACHA_FD_FLAG_CLOEXEC},
        PACHA_LAUNCH_LOG_GRANTS(PACHA_FD_RIGHT_TRANSFER),
        PACHA_LAUNCH_GRANT(bootstrap->device_fd, bootstrap->device_fd,
            PACHA_LAUNCH_DEVICE_DRIVER | PACHA_FD_RIGHT_TRANSFER),
        /* filed derives client-only handles for programs it launches. */
        PACHA_LAUNCH_GRANT(filed_endpoint_fd, filed_endpoint_fd,
            PACHA_LAUNCH_SERVER | PACHA_LAUNCH_CLIENT | PACHA_FD_RIGHT_DUP |
                PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SET_FLAGS),
        { .source_fd = (uint64_t)unix_path->a, .target_fd = (uint64_t)unix_path->a,
          .rights = PACHA_LAUNCH_SERVER, .flags = PACHA_FD_FLAG_PRIVATE | PACHA_FD_FLAG_CLOEXEC },
        PACHA_LAUNCH_GRANT(bootstrap_fd, bootstrap_fd, PACHA_LAUNCH_BLOB),
        PACHA_LAUNCH_GRANT(bootstrap->bootfs_fd, bootstrap->bootfs_fd,
            PACHA_LAUNCH_BLOB | PACHA_FD_RIGHT_TRANSFER),
    };
    status = load_elf_process("/sbin/filed.elf", image, bootstrap->filed_image_size,
        grants, 8, &loaded);
    (void)pacha_fd_close(pressure_export.b);
    (void)pacha_munmap(image, filed_map_size);
    (void)pacha_fd_close((pacha_fd_t)bootstrap->filed_image_fd);
    if (status != 0) {
        (void)pacha_fd_close(bootstrap_fd);
        (void)pacha_fd_close(filed_client_fd);
        (void)pacha_fd_close(filed_endpoint_fd);
        fprintf(stderr, "[seed0root] filed load failed status=%d\n", status);
        return status;
    }
    printf("[seed0root] filed image loaded\n");
    fflush(stdout);
    status = start_loaded_process(&loaded, "/sbin/filed.elf", bootstrap_fd, NULL);
    (void)pacha_fd_close(bootstrap_fd);
    if (status != 0) {
        (void)pacha_fd_close(filed_client_fd);
        (void)pacha_fd_close(filed_endpoint_fd);
        fprintf(stderr, "[seed0root] filed start failed status=%d\n", status);
        return status;
    }
    (void)pacha_fd_close(filed_endpoint_fd);
    printf("[seed0root] filed started\n");
    fflush(stdout);
    status = seed0root_send_storage_ready((pacha_fd_t)bootstrap->ready_channel_fd);
    (void)pacha_fd_close((pacha_fd_t)bootstrap->ready_channel_fd);
    if (status != 0) {
        (void)pacha_fd_close(filed_client_fd);
        fprintf(stderr, "[seed0root] storage ready send failed status=%d fd=%llu\n",
            status,
            (unsigned long long)bootstrap->ready_channel_fd);
        return status;
    }
    printf("[seed0root] storage ready signal sent\n");
    fflush(stdout);
    /* Register storage before optional rootfs services. The manager must
     * survive a headless root or a failed desktop/native service launch. */
    struct seed0root_root_devices root_devices;
    status = seed0root_receive_root_handoff(
        (pacha_fd_t)bootstrap->service_ready_channel_fd, &root_devices);
    if (status) { (void)pacha_fd_close(filed_client_fd); return status; }
    /* Local IPC and its trusted authority do not depend on NIC/device
     * discovery. The admin capability is not registered as a filed service
     * endpoint and is never part of a Linux exec manifest. */
    pacha_fd_t unix_admin_fd = -1;
    pacha_fd_t lpr_supervisor_endpoint_fd = -1;
    pacha_fd_t gpud_control_fd = -1;
    pacha_fd_t termd_fd = -1;
    pacha_fd_t inputd_fd = -1;
    struct live_console *console = NULL;
    status = seed0root_start_unixd(filed_client_fd, unix_path->b, &unix_admin_fd);
    if (status == 0) status = seed0root_start_lpr_supervisor(
        filed_client_fd, unix_admin_fd, (pacha_fd_t)bootstrap->power_channel_fd,
        &lpr_supervisor_endpoint_fd);
    if (status == 0) status = seed0root_filed_cutover_smoke(filed_client_fd);
    if (unix_admin_fd >= 16) (void)pacha_fd_close(unix_admin_fd);
    if (status != 0) {
        (void)pacha_fd_close(filed_client_fd);
        fprintf(stderr, "[seed0root] local IPC bootstrap failed status=%d\n", status);
        seed0root_close_root_devices(&root_devices);
        return status;
    }
    char installed_profile[128];
    const int installed_base_mode =
        seed0root_read_filed_text(filed_client_fd,
            "/etc/pacha_boot_profile", installed_profile,
            sizeof(installed_profile)) == 0 &&
        seed0root_profile_has_token(installed_profile, "installed-base");
    printf("[seed0root] installed profile=%s\n",
        installed_base_mode ? "base" : "desktop");
    const int physical_desktop_mode = installed_base_mode &&
        seed0root_profile_has_token(installed_profile, "physical-desktop");
    struct seed0root_live_usb_ready installed_ready = {.net_fd = -1};
    pacha_fd_t installed_log_fd = -1;
    pacha_fd_t installed_gpu_control = -1, installed_gpu_ready = -1;
    if (physical_desktop_mode) {
        status = seed0root_prepare_usb_ready(&installed_ready,
            (size_t)root_devices.metadata.device_count);
        if (status) { seed0root_close_root_devices(&root_devices); return status; }
        const int logged = seed0root_start_logd(filed_client_fd, &installed_log_fd);
        printf("[seed0root] installed desktop log status=%d\n", logged);
    }
    const int installed_console_mode = installed_base_mode &&
        bootstrap->framebuffer_paddr != 0 && bootstrap->framebuffer_size != 0 &&
        bootstrap->framebuffer_width != 0 && bootstrap->framebuffer_height != 0 &&
        bootstrap->framebuffer_pitch >= bootstrap->framebuffer_width;
    uint64_t installed_linux_clients = 0;
    status = seed0root_launch_root_services(
        filed_client_fd, &root_devices, &gpud_control_fd, physical_desktop_mode, 0,
        installed_base_mode, installed_console_mode, installed_log_fd,
        &termd_fd, &inputd_fd, physical_desktop_mode ? &installed_ready : NULL,
        &installed_linux_clients);
    if (!status && physical_desktop_mode) {
        const int gpu_status = seed0root_start_optional_gpu_probe(filed_client_fd,
            &root_devices, installed_log_fd,
            (installed_linux_clients & FILED_EXEC_SERVICE_NETD) != 0,
            &installed_gpu_control, &installed_gpu_ready);
        if (gpu_status)
            printf("[seed0root] installed GPU inspection unavailable status=%d; console continues\n", gpu_status);
        else if (installed_gpu_ready >= 16)
            installed_linux_clients |= FILED_EXEC_SERVICE_GPUD_DRM;
    }
    if (status == 0 && installed_console_mode) {
        const pacha_live_root_bootstrap_t console_boot = {
            .magic = PACHA_LIVE_ROOT_BOOTSTRAP_MAGIC,
            .size = sizeof(pacha_live_root_bootstrap_t),
            .framebuffer_paddr = bootstrap->framebuffer_paddr,
            .framebuffer_size = bootstrap->framebuffer_size,
            .width = bootstrap->framebuffer_width,
            .height = bootstrap->framebuffer_height,
            .pitch = bootstrap->framebuffer_pitch,
        };
        status = live_console_prepare(&console_boot,
            root_devices.metadata.devices, root_devices.fds,
            root_devices.metadata.device_count, termd_fd, inputd_fd,
            &console);
    }
    if (console)
        live_console_set_japanese_keymap(console, installed_base_mode &&
            seed0root_profile_has_token(installed_profile, "keymap-jp"));
    if (installed_console_mode)
        seed0root_close_root_devices(&root_devices);
    if (status != 0) {
        (void)pacha_fd_close(lpr_supervisor_endpoint_fd);
        (void)pacha_fd_close(filed_client_fd);
        fprintf(stderr, "[seed0root] rootfs service launch failed status=%d\n", status);
        return status;
    }
    status = seed0root_run_storage_services(filed_client_fd);
    if (status != 0) {
        if (gpud_control_fd >= 16) (void)pacha_fd_close(gpud_control_fd);
        (void)pacha_fd_close(lpr_supervisor_endpoint_fd);
        (void)pacha_fd_close(filed_client_fd);
        fprintf(stderr, "[seed0root] filed service failed status=%d\n", status);
        return status;
    }
    status = seed0root_register_termd_signal_supervisor(
        termd_fd,
        lpr_supervisor_endpoint_fd);
    if (status != 0) {
        if (gpud_control_fd >= 16) (void)pacha_fd_close(gpud_control_fd);
        (void)pacha_fd_close(lpr_supervisor_endpoint_fd);
        (void)pacha_fd_close(filed_client_fd);
        fprintf(stderr,
            "[seed0root] termd signal supervisor register failed status=%d\n",
            status);
        return status;
    }
    status = seed0root_spawn_lpr_services(
        filed_client_fd,
        lpr_supervisor_endpoint_fd,
        installed_base_mode,
        physical_desktop_mode && seed0root_profile_has_token(installed_profile, "niri"),
        seed0root_profile_has_token(installed_profile, "console-login"),
        console != NULL ? live_console_ctty(console) : NULL,
        installed_linux_clients);
#if defined(SEED0ROOT_GPUD_RESTART_TEST) && SEED0ROOT_GPUD_RESTART_TEST
    if (status == 0)
        status = seed0root_test_gpud_restart(
            filed_client_fd, gpud_control_fd);
#endif
    if (gpud_control_fd >= 16) {
        (void)pacha_fd_close(gpud_control_fd);
        gpud_control_fd = -1;
    }
#if defined(SEED0ROOT_UNIXD_CONTRACT_TEST) && SEED0ROOT_UNIXD_CONTRACT_TEST
    {
        const uint64_t deadline = seed0root_now_ns() + 90000000000ull;
        const pacha_fd_t timer = pacha_timerfd_create(100000000, 100000000,
            PACHA_FD_RIGHT_READ | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_CLOSE, 0);
        if (!status && timer < 16) status = -5;
        int completed = 0;
        while (!status && seed0root_now_ns() < deadline) {
            char result[16] = {0};
            if (seed0root_read_filed_text(filed_client_fd,
                    "/tmp/unixd-stop-test.done", result, sizeof(result)) == 0 &&
                strchr(result, '\n') != NULL) {
                completed = 1;
                if (strcmp(result, "0\n") != 0) status = -5;
                break;
            }
            struct pacha_pollfd tick = { .fd = timer, .events = PACHA_FD_EVENT_READABLE };
            uint64_t expirations;
            if (pacha_fd_wait_many(&tick, 1, PACHA_FD_WAIT_FOREVER) != 1 ||
                pacha_fd_read(timer, &expirations, sizeof(expirations)) != sizeof(expirations)) {
                status = -5;
                break;
            }
        }
        if (timer >= 16) (void)pacha_fd_close(timer);
        if (!status && !completed) status = -110;
        struct pacha_fd_info info = {0};
        const int netd_process = seed0root_test_netd_process;
        const int inspected = pacha_fd_get_info(netd_process, &info);
        if (!status && (inspected != 0 || info.extra != 4)) status = -5;
        const int resumed = netd_process < 16 ? -9 : (int)pacha_syscall2(
            PACHA_PROCESS_SYSCALL_CONTINUE, (uint64_t)netd_process, 18);
        if (!status) status = resumed;
        printf("UNIXD_NETD_STOP_TEST status=%d stopped_state=%llu resumed=%d native_status=%d\n",
            status, (unsigned long long)info.extra, resumed, seed0root_test_native_status);
        fflush(stdout);
        if (!status) status = seed0root_test_native_status;
        if (netd_process >= 16) (void)pacha_fd_close(netd_process);
        seed0root_test_netd_process = -1;
    }
#endif
#if defined(SEED0ROOT_NATIVE_FD_GROWTH_TEST) && SEED0ROOT_NATIVE_FD_GROWTH_TEST
    /* A Linux exec patches syscall instructions for the Linux ABI. Native
     * probes must use filed's native loader, after the host's full DONE gate.
     * /tmp is fresh for each boot; the exact marker prevents a partial write
     * from releasing this one-shot test. No permanent launch API is added. */
    if (!status) {
        const uint64_t deadline = seed0root_now_ns() + 2400000000000ull;
        const pacha_fd_t timer = pacha_timerfd_create(1000000000, 1000000000,
            PACHA_FD_RIGHT_READ | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_CLOSE, 0);
        if (timer < 16) status = -5;
        int requested = 0;
        while (!status && seed0root_now_ns() < deadline) {
            char command[32] = {0};
            if (!seed0root_read_filed_text(filed_client_fd,
                    "/tmp/s7fix-native-go", command, sizeof(command)) &&
                !strcmp(command, "S7_FIX_NATIVE_AFTER_FULL\n")) {
                requested = 1;
                break;
            }
            struct pacha_pollfd tick = { .fd = timer, .events = PACHA_FD_EVENT_READABLE };
            uint64_t expirations;
            if (pacha_fd_wait_many(&tick, 1, PACHA_FD_WAIT_FOREVER) != 1 ||
                pacha_fd_read(timer, &expirations, sizeof(expirations)) != sizeof(expirations)) status = -5;
        }
        if (timer >= 16) (void)pacha_fd_close(timer);
        if (!status && !requested) status = -110;
        if (!status) {
            const char *args[] = {"/cmd/native_fd_growth.elf"};
            printf("S7_FIX_NATIVE_BEGIN\n");
            fflush(stdout);
            status = seed0root_run_exec_path_smoke_expect(filed_client_fd,
                args[0], args, 1, NULL, "native-fd-growth", 0, 0);
        }
        /* The host also requires the probe's opened=4200 PASS between BEGIN
         * and DONE, so the optional-smoke ENOENT path cannot pass this gate. */
        printf("S7_FIX_NATIVE_DONE status=%d\n", status);
        fflush(stdout);
    }
#endif
    if (!physical_desktop_mode || status != 0) {
        (void)pacha_fd_close(lpr_supervisor_endpoint_fd);
        (void)pacha_fd_close(filed_client_fd);
    }
    if (status != 0) {
        live_console_destroy(console);
        if (termd_fd >= 16) (void)pacha_fd_close(termd_fd);
        if (inputd_fd >= 16) (void)pacha_fd_close(inputd_fd);
        fprintf(stderr, "[seed0root] Linux init launch failed status=%d\n", status);
        return status;
    }
    printf("[seed0root] storage ready\n");
    fflush(stdout);
    if (console != NULL) {
        printf("[seed0root] installed GOP console ready; init ctty=%s\n",
            live_console_ctty(console));
        fflush(stdout);
        live_console_finish_boot(console);
        char authorized_key[256];
        const int key_status = physical_desktop_mode ?
            seed0root_read_filed_text(filed_client_fd, "/root/.ssh/authorized_keys",
                authorized_key, sizeof(authorized_key)) : -1;
        struct seed0root_live_ssh ssh = {
            .devices = &installed_ready, .filed_fd = filed_client_fd,
            .supervisor_fd = lpr_supervisor_endpoint_fd,
            .gpu_client = installed_gpu_ready >= 16,
            .input_client = inputd_fd >= 16,
            .enabled = key_status == 0 &&
                strncmp(authorized_key, "ssh-ed25519 ", 12) == 0,
        };
        struct seed0root_live_runtime runtime = {
            .ssh = &ssh, .console = console,
            .gpu_control_fd = installed_gpu_control,
        };
        status = live_console_run(console,
            physical_desktop_mode ? seed0root_poll_live_runtime : NULL,
            physical_desktop_mode ? &runtime : NULL);
        if (physical_desktop_mode && installed_log_fd >= 16) {
            char detail[96];
            const int length = snprintf(detail, sizeof(detail),
                "GPU owner console loop exited status=%d", status);
            if (length > 0 && (size_t)length < sizeof(detail))
                (void)pacha_log_emit(installed_log_fd, PACHA_LOG_SOURCE_GPUD,
                    detail, (size_t)length);
        }
    }
    if (physical_desktop_mode) {
        seed0root_close_live_usb_ready(&installed_ready);
        if (installed_gpu_control >= 16) (void)pacha_fd_close(installed_gpu_control);
        if (installed_gpu_ready >= 16) (void)pacha_fd_close(installed_gpu_ready);
        if (installed_log_fd >= 16) (void)pacha_fd_close(installed_log_fd);
        (void)pacha_fd_close(lpr_supervisor_endpoint_fd);
        (void)pacha_fd_close(filed_client_fd);
    }
    live_console_destroy(console);
    if (termd_fd >= 16) (void)pacha_fd_close(termd_fd);
    if (inputd_fd >= 16) (void)pacha_fd_close(inputd_fd);
    return status;
}

static int launch_filed(const storage_seed0root_bootstrap_t *bootstrap)
{
    struct pacha_ipc_channel_pair path = { .a = -1, .b = -1 };
    int status = pacha_ipc_channel_create(&path, seed0root_channel_rights, 0);
    if (status != 0) return status;
    status = launch_filed_with_path(bootstrap, &path);
    (void)pacha_fd_close(path.a);
    (void)pacha_fd_close(path.b);
    return status;
}

/* Explicit BootFS test profile: run the real virtio/virgl owner on the
 * imported RAM root without requiring a desktop or copying a disk rootfs. */
static int seed0root_stage5_gpu(pacha_fd_t filed_fd,
    const struct seed0root_root_devices *devices) {
    int gpu = seed0root_find_root_device(devices, 0x1af4, 0x1010, 0x1050);
    if (gpu < 0) return -19;
    struct pacha_ipc_channel_pair ready = {.a=-1,.b=-1};
    struct pacha_ipc_channel_pair control = {.a=-1,.b=-1};
    pacha_fd_t endpoint = -1;
    int status = pacha_ipc_channel_create(&ready, seed0root_channel_rights, 0);
    if (!status) status = pacha_ipc_channel_create(&control, seed0root_channel_rights, 0);
    if (!status) {
        endpoint = pacha_ipc_endpoint_create(seed0root_channel_rights, 0);
        if (endpoint < 16) status = -12;
    }
    if (!status) {
        struct gpud_boot_config config = {.magic=GPUD_BOOT_CONFIG_MAGIC,
            .size=sizeof(config),.backend=GPUD_BACKEND_VIRTIO,
            .device_fd=SEED0ROOT_SERVICE_DEVICE_FD,
            .drm_endpoint_fd=SEED0ROOT_SERVICE_ENDPOINT_FD,
            .filed_endpoint_fd=240,.control_channel_fd=SEED0ROOT_SERVICE_NETD_FD,
            .ready_channel_fd=SEED0ROOT_SERVICE_READY_FD};
        memcpy(config.package_root,"/srv/kobox2",sizeof("/srv/kobox2"));
        struct pacha_process_fd_grant grants[] = {
            PACHA_LAUNCH_GRANT(devices->fds[gpu],SEED0ROOT_SERVICE_DEVICE_FD,
                PACHA_LAUNCH_DEVICE_DRIVER|PACHA_FD_RIGHT_TRANSFER),
            PACHA_LAUNCH_GRANT(endpoint,SEED0ROOT_SERVICE_ENDPOINT_FD,PACHA_LAUNCH_SERVER),
            PACHA_LAUNCH_GRANT(filed_fd,240,PACHA_LAUNCH_CLIENT),
            PACHA_LAUNCH_GRANT(control.b,SEED0ROOT_SERVICE_NETD_FD,PACHA_LAUNCH_SERVER|PACHA_FD_RIGHT_SEND),
            PACHA_LAUNCH_GRANT(ready.b,SEED0ROOT_SERVICE_READY_FD,PACHA_LAUNCH_SIGNAL),
            {.source_fd=pressure_manager_export,.target_fd=PACHA_PRESSURE_EXPORT_FD,
            .rights=PACHA_FD_RIGHT_INSPECT|PACHA_FD_RIGHT_CLOSE|PACHA_FD_RIGHT_SEND|PACHA_FD_RIGHT_TRANSFER,
            .flags=PACHA_FD_FLAG_PRIVATE|PACHA_FD_FLAG_CLOEXEC}};
        status = seed0root_exec_native_service(filed_fd,"/srv/gpud.elf",&config,sizeof(config),
            grants,sizeof(grants)/sizeof(grants[0]),0x5eed5000u);
    }
    if (ready.b>=16) (void)pacha_fd_close(ready.b);
    if (control.b>=16) (void)pacha_fd_close(control.b);
    if (!status) status = seed0root_wait_service_ready(ready.a,GPUD_BOOT_READY_MAGIC,"stage5-gpud");
    printf("[stage5] GPU sandbox ready status=%d\n",status);
    fflush(stdout);
    if (ready.a>=16) (void)pacha_fd_close(ready.a);
    if (endpoint>=16) (void)pacha_fd_close(endpoint);
    /* Retain the owner control peer while pressure is observed. */
    if (!status) for (;;) {
        uint64_t delay[2] = {1,0};
        (void)pacha_syscall1(PACHA_RUNTIME_SYSCALL_NANOSLEEP,(uintptr_t)delay);
    }
    if (control.a>=16) (void)pacha_fd_close(control.a);
    return status;
}

static int launch_live(const pacha_live_root_bootstrap_t *bootstrap)
{
    if (bootstrap == NULL ||
        bootstrap->magic != PACHA_LIVE_ROOT_BOOTSTRAP_MAGIC ||
        bootstrap->size != sizeof(*bootstrap) ||
        bootstrap->filed_endpoint_fd < 16 || bootstrap->unix_path_fd < 16 ||
        bootstrap->root_handoff_fd < 16 || bootstrap->power_channel_fd < 16)
        return -22;
    const pacha_fd_t filed_fd = (pacha_fd_t)bootstrap->filed_endpoint_fd;
    pacha_fd_t unix_admin_fd = -1;
    pacha_fd_t supervisor_fd = -1;
    pacha_fd_t termd_fd = -1;
    pacha_fd_t inputd_fd = -1;
    pacha_fd_t unused_gpud_fd = -1;
    pacha_fd_t gpu_probe_control_fd = -1;
    pacha_fd_t gpu_probe_ready_fd = -1;
    pacha_fd_t log_endpoint_fd = -1;
    uint64_t live_linux_clients = 0;
    struct live_console *console = NULL;
    struct seed0root_live_usb_ready usb_ready = {0};
    usb_ready.net_fd = -1;
    storage_pressure_export = PACHA_PRESSURE_EXPORT_FD;
    struct seed0root_root_devices devices;
    int status = seed0root_receive_root_handoff(
        (pacha_fd_t)bootstrap->root_handoff_fd, &devices);
    if (status) return status;
    char stage5_profile[32];
    int stage5_status = seed0root_read_filed_text(filed_fd,
        "/etc/pacha/stage5-gpu",stage5_profile,sizeof(stage5_profile));
    if (!stage5_status) {
        if (strcmp(stage5_profile,"virtio-gpu/virgl\n")) return -22;
        return seed0root_stage5_gpu(filed_fd,&devices);
    }
    if (stage5_status != -2) return stage5_status;
    status = seed0root_start_unixd(filed_fd,
        (pacha_fd_t)bootstrap->unix_path_fd, &unix_admin_fd);
    if (status == 0) status = seed0root_start_lpr_supervisor(
        filed_fd, unix_admin_fd, (pacha_fd_t)bootstrap->power_channel_fd, &supervisor_fd);
    (void)pacha_fd_close((pacha_fd_t)bootstrap->power_channel_fd);
    if (unix_admin_fd >= 16) (void)pacha_fd_close(unix_admin_fd);
    if (status != 0) { seed0root_close_root_devices(&devices); return status; }
    /* Diagnostic storage is optional: failure must not prevent an offline
     * live shell, and producers retain their early serial fallback. */
    const int log_status = seed0root_start_logd(filed_fd, &log_endpoint_fd);
    printf("[seed0root] live service log %s%s\n",
        log_status == 0 ? "/run/pacha/service.log" : "unavailable",
        log_status == 0 ? "" : " (serial fallback)");
    fflush(stdout);
    if (status == 0) {
        printf("[seed0root] live framebuffer paddr=0x%llx size=%llu %llux%llu pitch=%llu\n",
            (unsigned long long)bootstrap->framebuffer_paddr,
            (unsigned long long)bootstrap->framebuffer_size,
            (unsigned long long)bootstrap->width,
            (unsigned long long)bootstrap->height,
            (unsigned long long)bootstrap->pitch);
        for (uint64_t i = 0; i < devices.metadata.device_count; i++) {
            const struct pacha_root_device_record *device = &devices.metadata.devices[i];
            if ((device->class_code >> 16) != 3) continue;
            for (unsigned bar = 0; bar < 6; bar++) {
                struct pacha_capsule_bar_info info;
                if (pacha_capsule_pci_bar_info(devices.fds[i], bar, &info) == 0 && info.size)
                    printf("[seed0root] display %04llx:%04llx BAR%u [%llx,%llx] flags=%llx\n",
                        (unsigned long long)device->vendor_id,
                        (unsigned long long)device->device_id, bar,
                        (unsigned long long)info.start,
                        (unsigned long long)info.end,
                        (unsigned long long)info.flags);
            }
        }
        fflush(stdout);
    }
    if (status == 0) {
        status = seed0root_prepare_usb_ready(&usb_ready,
            (size_t)devices.metadata.device_count);
    }
    char installer_marker[32];
    const int installer_marker_status = status == 0 ?
        seed0root_read_filed_text(filed_fd, "/etc/pacha/installer-mode",
            installer_marker, sizeof(installer_marker)) : status;
    const int installer_mode = installer_marker_status == 0 &&
        strcmp(installer_marker, "installer-v1\n") == 0;
    if (status == 0) status = seed0root_launch_root_services(
        filed_fd, &devices, &unused_gpud_fd, 1, installer_mode, 0, 1,
        log_endpoint_fd,
        &termd_fd, &inputd_fd,
        &usb_ready, &live_linux_clients);
    if (status == 0) {
        const int gpu_status = seed0root_start_optional_gpu_probe(filed_fd,
            &devices, log_endpoint_fd,
            (live_linux_clients & FILED_EXEC_SERVICE_NETD) != 0,
            &gpu_probe_control_fd,
            &gpu_probe_ready_fd);
        if (gpu_status != 0)
            printf("[seed0root] optional GPU inspection unavailable status=%d; live shell continues\n",
                gpu_status);
    }
    if (log_endpoint_fd >= 16) {
        (void)pacha_fd_close(log_endpoint_fd);
        log_endpoint_fd = -1;
    }
    if (status == 0) status = live_console_prepare(bootstrap,
        devices.metadata.devices, devices.fds, devices.metadata.device_count,
        termd_fd, inputd_fd, &console);
    seed0root_close_root_devices(&devices);
    if (status == 0) status = seed0root_register_termd_signal_supervisor(
        termd_fd, supervisor_fd);
    /* Diagnostics must remain reachable while the installer owns the console
     * and while its formatter children are running. No disk ports are granted
     * to SSH; it retains the same namespace/network authority as the live shell. */
    struct seed0root_live_ssh ssh = {0};
    if (status == 0) {
        char authorized_key[256];
        const int key_status = seed0root_read_filed_text(filed_fd,
            "/root/.ssh/authorized_keys", authorized_key,
            sizeof(authorized_key));
        ssh = (struct seed0root_live_ssh){
            .devices = &usb_ready,
            .filed_fd = filed_fd,
            .supervisor_fd = supervisor_fd,
            .gpu_client = gpu_probe_ready_fd >= 16,
            .input_client = inputd_fd >= 16,
            .enabled = key_status == 0 &&
                strncmp(authorized_key, "ssh-ed25519 ", 12) == 0,
        };
    }
    int installer_start_status=0;
    uint64_t installer_result=0;
    if (status == 0)
        seed0root_record_installer_boot(filed_fd,"mode-decision",
            installer_marker_status,installer_mode,0,0,&usb_ready);
    if (status == 0 && installer_mode) {
        seed0root_record_installer_boot(filed_fd,"waiting-sources",
            installer_marker_status,1,0,0,&usb_ready);
        installer_start_status = seed0root_wait_installer_sources(&usb_ready);
        seed0root_record_installer_boot(filed_fd,"sources-ready",
            installer_marker_status,1,installer_start_status,0,&usb_ready);
        if (!installer_start_status) {
            seed0root_record_installer_boot(filed_fd,"launching-ui",
                installer_marker_status,1,0,0,&usb_ready);
            installer_start_status = seed0root_run_live_installer(filed_fd,
                supervisor_fd, termd_fd, live_console_ctty(console),
                &usb_ready, console, &ssh, &installer_result);
            seed0root_record_installer_boot(filed_fd,"ui-returned",
                installer_marker_status,1,installer_start_status,installer_result,&usb_ready);
        }
        if (installer_start_status)
            fprintf(stderr,
                "[seed0root] installer unavailable status=%d; starting recovery shell\n",
                installer_start_status);
        /* An installer failure must leave a recovery shell available. The
         * native installer itself fails closed before or after DISARM. */
    }
    if (status == 0) {
        const seed0root_linux_service_t shell = {
            .account = "root",
            .filed_rights = SEED0ROOT_FILE_NAMESPACE,
            /* Readiness may change while the installer imports its desktop.
             * Endpoint registration, not an initializing/ready snapshot,
             * determines which capabilities ash and its children inherit. */
            .clients = live_linux_clients |
                (gpu_probe_ready_fd >= 16 ? FILED_EXEC_SERVICE_GPUD_DRM : 0),
            .ctty = live_console_ctty(console),
            .argc = 1,
            .argv = {"/bin/ash"},
        };
        lprs_process_state_t state = {0};
        pacha_fd_t shell_bootstrap_fd = -1;
        status = seed0root_register_lpr_service(supervisor_fd, &shell,
            &state, &shell_bootstrap_fd);
        if (status == 0) status = seed0root_spawn_registered_lpr_service(
            filed_fd, supervisor_fd, &shell, &state, shell_bootstrap_fd,
            NULL);
        else if (state.token) seed0root_cancel_lpr_exec(supervisor_fd, state.token);
        if (shell_bootstrap_fd >= 16) (void)pacha_fd_close(shell_bootstrap_fd);
    }
    if (status == 0) {
        printf("[seed0root] live SSH %s\n",
            ssh.enabled ? "public key configured; waiting for netd" :
                "disabled (no Ed25519 authorized key)");
        fflush(stdout);
        /* Keep asynchronous netd independent of ash, but allow a bounded
         * interval for a useful initial boot report. Never inject later
         * status lines into an interactive TTY behind the shell's back. */
        if (usb_ready.net_state == 1 && usb_ready.net_fd >= 16) {
            struct pacha_pollfd event = {.fd = usb_ready.net_fd,
                .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP};
            /* FD wait deadlines are scheduler ticks (1 ms), not nanoseconds. */
            (void)pacha_fd_wait_many(&event, 1, 5000);
        }
        seed0root_poll_live_usb_ready(&usb_ready);
        /* Autonegotiation can finish immediately after probe. Sample one
         * further bounded link event before freezing the boot history. */
        if (usb_ready.net_state == 2 && !usb_ready.net_carrier &&
            usb_ready.net_fd >= 16) {
            struct pacha_pollfd event = {.fd = usb_ready.net_fd,
                .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP};
            (void)pacha_fd_wait_many(&event, 1, 2000);
            seed0root_poll_live_usb_ready(&usb_ready);
        }
        live_console_report_usb_boot(console, usb_ready.fds, usb_ready.usb_count);
        live_console_report_net_boot(console, usb_ready.net_state,
            usb_ready.net_status, usb_ready.net_stage,
            usb_ready.net_carrier, usb_ready.net_mtu,
            usb_ready.net_nic_step, usb_ready.net_detail,
            usb_ready.net_loaded, usb_ready.net_pci_bound,
            usb_ready.net_source, usb_ready.net_line,
            usb_ready.net_fault_vector, usb_ready.net_fault_error_code,
            usb_ready.net_fault_core_relative, usb_ready.net_fault_ip,
            usb_ready.net_fault_address);
        printf("[seed0root] live RAM services connected; ash ctty=%s\n",
            live_console_ctty(console));
        fflush(stdout);
        live_console_finish_boot(console);
        if (installer_start_status)
            live_console_report_installer_error(console,installer_start_status);
        struct seed0root_live_runtime runtime = {
            .ssh = &ssh,
            .console = console,
            .gpu_control_fd = gpu_probe_control_fd,
        };
        status = live_console_run(console, seed0root_poll_live_runtime, &runtime);
    }
    seed0root_close_live_usb_ready(&usb_ready);
    if (gpu_probe_control_fd >= 16) (void)pacha_fd_close(gpu_probe_control_fd);
    if (gpu_probe_ready_fd >= 16) (void)pacha_fd_close(gpu_probe_ready_fd);
    live_console_destroy(console);
    if (termd_fd >= 16) (void)pacha_fd_close(termd_fd);
    if (inputd_fd >= 16) (void)pacha_fd_close(inputd_fd);
    if (supervisor_fd >= 16) (void)pacha_fd_close(supervisor_fd);
    return status;
}

int main(int argc, char **argv)
{
    (void)argc;
    printf("[seed0root] start\n");
    fflush(stdout);
    pacha_fd_t bootstrap_fd = -1;
    int bootstrap_status = find_seed0root_bootstrap_fd(argv, &bootstrap_fd);
    if (bootstrap_status != 0) {
        fprintf(stderr, "[seed0root] bootstrap lookup failed status=%d\n", bootstrap_status);
        return 4;
    }
    printf("[seed0root] bootstrap fd=%ld\n", bootstrap_fd);
    fflush(stdout);
    storage_seed0root_bootstrap_t bootstrap;
    bootstrap_status = read_bootstrap_fd(bootstrap_fd, &bootstrap, sizeof(bootstrap), "seed0root");
    (void)pacha_fd_fcntl(bootstrap_fd, PACHA_FD_FCNTL_SET_FLAGS,
        0, PACHA_FD_FLAG_INHERIT);
    (void)pacha_fd_close(bootstrap_fd);
    if (bootstrap_status == 0 &&
        bootstrap.magic == PACHA_LIVE_ROOT_BOOTSTRAP_MAGIC) {
        pacha_live_root_bootstrap_t live;
        memcpy(&live, &bootstrap, sizeof(live));
        const int live_status = launch_live(&live);
        if (live_status != 0)
            fprintf(stderr, "[seed0root] live launch failed status=%d\n",
                live_status);
        return live_status == 0 ? 0 : 4;
    }
    printf("[seed0root] bootstrap read status=%d magic=0x%llx device_fd=%llu ready_fd=%llu service_ready_fd=%llu filed_fd=%llu filed_size=%llu bootfs_fd=%llu\n",
        bootstrap_status,
        (unsigned long long)bootstrap.magic,
        (unsigned long long)bootstrap.device_fd,
        (unsigned long long)bootstrap.ready_channel_fd,
        (unsigned long long)bootstrap.service_ready_channel_fd,
        (unsigned long long)bootstrap.filed_image_fd,
        (unsigned long long)bootstrap.filed_image_size,
        (unsigned long long)bootstrap.bootfs_fd);
    fflush(stdout);
    if (bootstrap_status != 0 ||
        bootstrap.magic != STORAGE_SEED0ROOT_BOOTSTRAP_MAGIC ||
        bootstrap.device_fd < 16 ||
        bootstrap.ready_channel_fd < 16 ||
        bootstrap.service_ready_channel_fd < 16 ||
        bootstrap.power_channel_fd < 16 ||
        bootstrap.filed_image_fd < 16 ||
        bootstrap.filed_image_size == 0 ||
        bootstrap.bootfs_fd < 16 || bootstrap.bootfs_size < 104 ||
        !storage_root_uuid_valid(bootstrap.root_partuuid) ||
        !storage_root_uuid_valid(bootstrap.root_uuid) ||
        !storage_root_fstype_valid(bootstrap.root_fstype))
    {
        fprintf(stderr, "[seed0root] bootstrap invalid status=%d\n", bootstrap_status);
        fflush(stderr);
        return 4;
    }
    printf("[seed0root] filed launching\n");
    fflush(stdout);
    int launch_status = launch_filed(&bootstrap);
    if (launch_status != 0) {
        fprintf(stderr, "[seed0root] filed launch failed status=%d\n", launch_status);
        return 5;
    }
    printf("[seed0root] ready\n");
    fflush(stdout);
    fflush(stderr);
    return 0;
}
