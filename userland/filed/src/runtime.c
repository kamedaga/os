#include "filed/runtime.h"
#include "filed/storage_owner.h"
#ifdef FILED_SUBSCRIPTION
#include "filed/volume.h"
#else
#include "filed/live_bootstrap.h"
#include "pacha/ipc.h"
#include "pacha/syscall.h"
#endif
#include <errno.h>
#include <elf.h>
#include <limits.h>
#include <string.h>

#ifndef FILED_SUBSCRIPTION
static pacha_fd_t bootstrap_fd(char **argv, filed_runtime_t *rt)
{
    if (!argv)
        return -EINVAL;
    char **p = argv;
    while (*p)
        ++p;
    ++p;
    while (*p)
        ++p;
    ++p;
    const uint64_t *aux = (const uint64_t *)(const void *)p;
    uint64_t phent = 0;
    pacha_fd_t bootstrap = -ENOENT;
    for (unsigned i = 0; i < 64; ++i) {
        if (!aux[2 * i])
            break;
        if (aux[2 * i] == AT_PHDR)
            rt->executable_phdr = aux[2 * i + 1];
        if (aux[2 * i] == AT_PHNUM)
            rt->executable_phnum = aux[2 * i + 1];
        if (aux[2 * i] == AT_PHENT)
            phent = aux[2 * i + 1];
        if (aux[2 * i] == PACHA_AT_BOOTSTRAP_FD)
            bootstrap = aux[2 * i + 1] >= 16 && aux[2 * i + 1] < PACHA_THREAD_SELF_FD
                            ? (int)aux[2 * i + 1]
                            : -EINVAL;
    }
    if (phent != sizeof(Elf64_Phdr) || !rt->executable_phdr || !rt->executable_phnum ||
        rt->executable_phnum > 128)
        return -EINVAL;
    return bootstrap;
}
#endif

void filed_runtime_init(filed_runtime_t *rt)
{
    if (!rt)
        return;
    memset(rt, 0, sizeof(*rt));
    rt->bootstrap_fd = rt->client_endpoint_fd = rt->unix_path_fd = -1;
    rt->live_bootfs_fd = rt->live_ready_fd = -1;
    rt->netd_socket_endpoint_fd = rt->termd_tty_endpoint_fd = -1;
    rt->gpud_drm_endpoint_fd = rt->inputd_input_endpoint_fd = rt->audiod_pcm_endpoint_fd = -1;
    rt->storage_generation = 1;
    rt->owner_client = rt->client_sequence = 1;
}
#ifndef FILED_SUBSCRIPTION
int filed_runtime_bootstrap(filed_runtime_t *rt, char **argv)
{
    if (!rt)
        return -EINVAL;
    pacha_fd_t fd = bootstrap_fd(argv, rt);
    if (fd < 16)
        return fd;
    rt->bootstrap_fd = fd;
    struct pacha_fd_info info;
    uint64_t magic = 0;
    if (pacha_fd_get_info(fd, &info) || info.kind != PACHA_FD_KIND_VMO ||
        info.size < sizeof(magic) ||
        pacha_fd_read(fd, &magic, sizeof(magic)) != (long)sizeof(magic))
        return -EINVAL;
    pacha_system_info_t memory = {0};
    if (pacha_syscall1(PACHA_RUNTIME_SYSCALL_SYSTEM_INFO, (uintptr_t)&memory))
        return -EIO;
    rt->snapshots.limit = memory.total_usable_memory_bytes / 8;
    if (rt->snapshots.limit > UINT64_C(768) * 1024 * 1024)
        rt->snapshots.limit = UINT64_C(768) * 1024 * 1024;
    if (magic == FILED_LIVE_BOOTSTRAP_MAGIC) {
        filed_live_bootstrap_t live = {.magic = magic};
        if (info.size < sizeof(live) ||
            pacha_fd_read(fd, (uint8_t *)&live + sizeof(magic), sizeof(live) - sizeof(magic)) !=
                (long)(sizeof(live) - sizeof(magic)) ||
            live.bootfs_fd < 16 || live.bootfs_fd >= PACHA_THREAD_SELF_FD ||
            live.public_endpoint_fd < 16 || live.public_endpoint_fd >= PACHA_THREAD_SELF_FD ||
            live.ready_channel_fd < 16 || live.ready_channel_fd >= PACHA_THREAD_SELF_FD ||
            live.unix_path_fd < 16 || live.unix_path_fd >= PACHA_THREAD_SELF_FD ||
            live.bootfs_size < 104 || live.bootfs_size > FILED_LIVE_BOOTFS_MAX_BYTES)
            return -EINVAL;
        /* A bounded resource budget for the existing filesystem core. RAM
         * root imports and installer staging share Linux tmpfs accounting;
         * there is no disk discovery or device capability in this owner. */
        uint64_t ram = memory.total_usable_memory_bytes / 2;
        if (ram > (UINT64_C(4) << 30))
            ram = UINT64_C(4) << 30;
        ram &= ~UINT64_C(4095);
        if (ram < (UINT64_C(256) << 20))
            return -ENOMEM;
        rt->live_root = 1;
        rt->live_bootfs_fd = (pacha_fd_t)live.bootfs_fd;
        rt->live_bootfs_size = live.bootfs_size;
        rt->live_ready_fd = (pacha_fd_t)live.ready_channel_fd;
        rt->client_endpoint_fd = (pacha_fd_t)live.public_endpoint_fd;
        rt->unix_path_fd = (pacha_fd_t)live.unix_path_fd;
        rt->bootstrap.queue_arena_bytes = 16u << 20;
        return filed_storage_owner_create_ram(
            rt->live_bootfs_fd, live.bootfs_size, ram, &rt->storage);
    }
    storage_filed_bootstrap_t bootstrap = {.magic = magic};
    if (magic != STORAGE_FILED_BOOTSTRAP_MAGIC || info.size < sizeof(bootstrap) ||
        pacha_fd_read(
            fd, (uint8_t *)&bootstrap + sizeof(magic), sizeof(bootstrap) - sizeof(magic)) !=
            (long)(sizeof(bootstrap) - sizeof(magic)) ||
        bootstrap.control_fd < 16 || bootstrap.control_fd >= PACHA_THREAD_SELF_FD ||
        bootstrap.unix_path_fd < 16 || bootstrap.unix_path_fd >= PACHA_THREAD_SELF_FD ||
        bootstrap.bootfs_fd < 16 || bootstrap.bootfs_fd >= PACHA_THREAD_SELF_FD ||
        !bootstrap.bootfs_size)
        return -EINVAL;
    rt->bootstrap = bootstrap;
    rt->client_endpoint_fd = (pacha_fd_t)bootstrap.control_fd;
    rt->unix_path_fd = (pacha_fd_t)bootstrap.unix_path_fd;
    return filed_storage_owner_create(
        (pacha_fd_t)bootstrap.bootfs_fd, bootstrap.bootfs_size, &bootstrap, &rt->storage);
}

#endif

int filed_runtime_mount_root(filed_runtime_t *rt)
{
    if (!rt || !rt->storage)
        return -EINVAL;
#ifdef FILED_SUBSCRIPTION
    int status = filed_volume_start(rt);
#else
    int status = filed_storage_owner_start(rt->storage);
#endif
    if (status)
        return status;
    kb2_fs_request_t hello = {.opcode = KB2_FILESYSTEM_OP_HELLO};
    kb2_fs_response_t response;
    status = filed_owner_control(rt, &hello, NULL, KB2_FILESYSTEM_REQUEST_SIZE, &response);
    if (status)
        return status;
    /* 所有者の ID は管理端と実行ファイルの読み出し専用。一般の接続には別のIDを割り当てる。 */
    uint8_t bytes[KB2_FILESYSTEM_REQUEST_SIZE + KB2_FILESYSTEM_CREDENTIALS_SIZE] = {0};
    kb2_fs_credentials_t credentials = {.umask = 0022,
                                        .cap_permitted = KB2_FILESYSTEM_CREDENTIAL_CAP_VALID_MASK,
                                        .cap_effective = KB2_FILESYSTEM_CREDENTIAL_CAP_VALID_MASK};
    status = kb2_fs_credentials_encode(
        bytes + KB2_FILESYSTEM_REQUEST_SIZE, KB2_FILESYSTEM_CREDENTIALS_SIZE, &credentials);
    kb2_fs_request_t register_owner = {
        .opcode = KB2_FILESYSTEM_OP_CLIENT_REGISTER,
        .client = rt->owner_client,
        .credential_generation = 1,
        .capabilities = KB2_FILESYSTEM_RIGHTS_VALID_MASK,
        .data = {KB2_FILESYSTEM_REQUEST_SIZE, KB2_FILESYSTEM_CREDENTIALS_SIZE}};
    if (!status)
        status = filed_owner_control(rt, &register_owner, bytes, sizeof(bytes), &response);
#ifndef FILED_SUBSCRIPTION
    if (!status && rt->live_root)
        status = filed_live_root_import(rt);
#endif
    return status;
}
