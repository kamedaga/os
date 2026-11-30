// SPDX-License-Identifier: MIT
#include "lpr_sysv_shm.h"
#include "lpr_filed_internal.h"
#include "lpr_process/client.h"
#include "support/string.h"
#include "support/syscall.h"

#include <lpr_supervisor/ipc_protocol.h>
#include <pachaos/abi.h>

enum {
    SHM_MAX_ATTACHMENTS = 4096,
    SHM_PAGE_SIZE = 4096,
    SHM_RDONLY = 010000,
    SHM_RND = 020000,
    SHM_REMAP = 040000,
    IPC_RMID = 0,
    IPC_SET = 1,
    IPC_STAT = 2,
    IPC_64 = 0x100,
};

typedef struct shm_attachment {
    uint64_t base;
    int32_t id;
    uint32_t pieces;
} shm_attachment_t;

typedef struct shm_piece {
    uint64_t begin, end;
    uint32_t attachment;
} shm_piece_t;

/* Fork copies this ledger with the VM. The same lock covers changes to
 * addresses or counts through the clone transaction and to the VM at reuse. */
static volatile uint32_t shm_lock;
static shm_attachment_t attachments[SHM_MAX_ATTACHMENTS];
static shm_piece_t pieces[SHM_MAX_ATTACHMENTS];
static uint32_t piece_count;

void lpr_shm_mapping_lock(void) { lpr_state_lock(&shm_lock); }
void lpr_shm_mapping_unlock(void) { lpr_state_unlock(&shm_lock); }
void lpr_shm_after_fork_child(void) { shm_lock = 0; }

static int64_t call_shm(unsigned op, int32_t id_or_key, uint32_t flags,
    uint64_t size, lprs_shm_stat_t *stat, uint64_t *result, pacha_fd_t *mapping)
{
    lpr_linux_process_state_init();
    if (!lpr_supervisor_enabled) return -LPR_LINUX_ENOSYS;
    void *page = NULL;
    const pacha_fd_t wire = lpr_create_standalone_wire_page(&page);
    if (wire < 16) return wire < 0 ? wire : -LPR_LINUX_EIO;
    lprs_shm_request_t *data = lpr_process_client_payload(page);
    *data = (lprs_shm_request_t){
        .token = lpr_supervisor_token, .size = size, .operation = op,
        .flags = flags, .id_or_key = id_or_key,
    };
    if (op == LPRS_SHM_SET) data->stat = *stat;
    const int64_t status = lpr_process_client_call_with_reply_fd(&lpr_request_id,
        lpr_pacha_status_to_errno, LPRS_OP_SYSV_SHM, wire, page, sizeof(*data),
        -1, result, mapping);
    if (!status && op == LPRS_SHM_STAT) *stat = data->stat;
    lpr_destroy_standalone_wire_page(wire, page);
    return status;
}

int64_t lpr_linux_shmget(int32_t key, uint64_t size, uint32_t flags)
{
    uint64_t id = 0;
    const int64_t status = call_shm(LPRS_SHM_GET, key, flags, size, NULL, &id, NULL);
    return status ? status : (int64_t)id;
}

static void drop_piece(uint32_t i)
{
    const uint32_t group = pieces[i].attachment;
    pieces[i] = pieces[--piece_count];
    if (--attachments[group].pieces) return;
    (void)call_shm(LPRS_SHM_DETACH, attachments[group].id, 0, 0, NULL, NULL, NULL);
    attachments[group].base = 0;
}

static uint64_t range_end(uint64_t start, uint64_t size)
{
    const uint64_t mask = SHM_PAGE_SIZE - 1;
    if (size > UINT64_MAX - mask) return UINT64_MAX;
    size = (size + mask) & ~mask;
    return size > UINT64_MAX - start ? UINT64_MAX : start + size;
}

int lpr_shm_overlaps(uint64_t address, uint64_t size)
{
    const uint64_t end = range_end(address, size);
    for (uint32_t i = 0; i < piece_count; ++i)
        if (pieces[i].begin < end && address < pieces[i].end) return 1;
    return 0;
}

void lpr_shm_forget_range(uint64_t address, uint64_t size)
{
    if (!size) return;
    const uint64_t end = range_end(address, size);
    for (uint32_t i = 0; i < piece_count;) {
        shm_piece_t *piece = &pieces[i];
        if (end <= piece->begin || address >= piece->end) {
            ++i;
        } else if (address <= piece->begin && end >= piece->end) {
            drop_piece(i);
        } else if (address <= piece->begin) {
            piece->begin = end;
            ++i;
        } else if (end >= piece->end) {
            piece->end = address;
            ++i;
        } else {
            /* The caller checks capacity before changing the native mapping
             * so we can keep both surviving pieces without guessing later. */
            pieces[piece_count++] = (shm_piece_t){ end, piece->end, piece->attachment };
            ++attachments[piece->attachment].pieces;
            piece->end = address;
            ++i;
        }
    }
}

int lpr_shm_can_forget(uint64_t address, uint64_t size)
{
    if (!size || piece_count < SHM_MAX_ATTACHMENTS) return 1;
    const uint64_t end = range_end(address, size);
    for (uint32_t i = 0; i < piece_count; ++i)
        if (pieces[i].begin < address && end < pieces[i].end) return 0;
    return 1;
}

int64_t lpr_linux_shmat(int32_t id, uint64_t address, uint32_t flags)
{
    if (flags & ~(SHM_RDONLY | SHM_RND | SHM_REMAP)) return -LPR_LINUX_EINVAL;
    if (address & (SHM_PAGE_SIZE - 1)) {
        if (!(flags & SHM_RND)) return -LPR_LINUX_EINVAL;
        address &= ~(uint64_t)(SHM_PAGE_SIZE - 1);
    }
    if (!address && (flags & SHM_REMAP)) return -LPR_LINUX_EINVAL;
    lpr_shm_mapping_lock();
    int64_t status = -LPR_LINUX_ENOMEM;
    if (piece_count == SHM_MAX_ATTACHMENTS) goto done;
    uint32_t slot = 0;
    while (attachments[slot].pieces) ++slot;
    uint64_t size = 0;
    pacha_fd_t mapping = -1;
    status = call_shm(LPRS_SHM_ATTACH, id, flags & SHM_RDONLY, 0, NULL, &size, &mapping);
    if (status) goto done;
    if ((flags & SHM_REMAP) && piece_count + 1 == SHM_MAX_ATTACHMENTS) {
        const uint64_t end = range_end(address, size);
        for (uint32_t i = 0; i < piece_count; ++i) {
            if (pieces[i].begin < address && end < pieces[i].end) {
                (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)mapping);
                (void)call_shm(LPRS_SHM_DETACH, id, 0, 0, NULL, NULL, NULL);
                status = -LPR_LINUX_ENOMEM;
                goto done;
            }
        }
    }
    uint64_t native_flags = PACHAOS_MMAP_SHARED;
    if (address)
        native_flags |= flags & SHM_REMAP ? PACHAOS_MMAP_FIXED : PACHAOS_MMAP_FIXED_NOREPLACE;
    const uint64_t prot = PACHAOS_PROT_READ | (flags & SHM_RDONLY ? 0 : PACHAOS_PROT_WRITE);
    int64_t raw = lpr_drm_native_mmap(mapping, address, size, prot, native_flags, 0);
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)mapping);
    if (raw < SHM_PAGE_SIZE) {
        status = lpr_pacha_status_to_errno(raw);
        if (!status || (address && status == -LPR_LINUX_EPERM) ||
            status == -LPR_LINUX_EEXIST) status = -LPR_LINUX_EINVAL;
        (void)call_shm(LPRS_SHM_DETACH, id, 0, 0, NULL, NULL, NULL);
        goto done;
    }
    if (flags & SHM_REMAP) lpr_shm_forget_range((uint64_t)raw, size);
    attachments[slot] = (shm_attachment_t){ (uint64_t)raw, id, 1 };
    pieces[piece_count++] = (shm_piece_t){ (uint64_t)raw, (uint64_t)raw + size, slot };
    status = raw;
done:
    lpr_shm_mapping_unlock();
    return status;
}

int64_t lpr_linux_shmdt(uint64_t address)
{
    if (!address || address & (SHM_PAGE_SIZE - 1)) return -LPR_LINUX_EINVAL;
    lpr_shm_mapping_lock();
    int64_t status = -LPR_LINUX_EINVAL;
    uint32_t group = SHM_MAX_ATTACHMENTS;
    for (uint32_t i = 0; i < piece_count; ++i) {
        const uint32_t candidate = pieces[i].attachment;
        if (attachments[candidate].base != address) continue;
        group = candidate;
        if (pieces[i].begin == address) break;
    }
    if (group == SHM_MAX_ATTACHMENTS) goto done;
    for (uint32_t i = 0; i < piece_count;) {
        const shm_piece_t piece = pieces[i];
        if (piece.attachment != group) {
            ++i;
            continue;
        }
        status = lpr_pacha_status_to_errno(lpr_drm_native_munmap(piece.begin, piece.end - piece.begin));
        if (status) goto done;
        drop_piece(i);
    }
done:
    lpr_shm_mapping_unlock();
    return status;
}

static int usable_user_buffer(uint64_t address, uint64_t size, uint64_t prot)
{
    if (!lpr_user_range_plausible(address, size)) return 0;
    const uint64_t end = address + size;
    while (address < end) {
        pacha_vm_mapping_info_t vm;
        if (lpr_pacha_syscall3(PACHAOS_SYSCALL_VM_QUERY, address,
                (uint64_t)(uintptr_t)&vm, sizeof(vm)) ||
            vm.start > address || vm.size > UINT64_MAX - vm.start ||
            vm.start + vm.size <= address || !(vm.prot & prot))
            return 0;
        address = vm.start + vm.size;
    }
    return 1;
}

int64_t lpr_linux_shmctl(int32_t id, unsigned command, uint64_t buffer)
{
    lprs_shm_stat_t stat = {0};
    switch (command & ~IPC_64) {
    case IPC_RMID:
        return call_shm(LPRS_SHM_REMOVE, id, 0, 0, NULL, NULL, NULL);
    case IPC_SET:
        if (!usable_user_buffer(buffer, sizeof(stat), PACHAOS_PROT_READ)) return -LPR_LINUX_EFAULT;
        lpr_memcpy(&stat, (const void *)(uintptr_t)buffer, sizeof(stat));
        return call_shm(LPRS_SHM_SET, id, 0, 0, &stat, NULL, NULL);
    case IPC_STAT: {
        if (!usable_user_buffer(buffer, sizeof(stat), PACHAOS_PROT_WRITE)) return -LPR_LINUX_EFAULT;
        const int64_t status = call_shm(LPRS_SHM_STAT, id, 0, 0, &stat, NULL, NULL);
        if (!status) lpr_memcpy((void *)(uintptr_t)buffer, &stat, sizeof(stat));
        return status;
    }
    default:
        return -LPR_LINUX_EINVAL;
    }
}
