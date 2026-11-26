#include "lpr_mincore.h"
#include "lpr_filed_internal.h"
#include <personality/lpr_image_abi.h>

extern unsigned char lpr_mincore_store_byte[], lpr_mincore_store_bad[];
uintptr_t lpr_mincore_fault_target(uint64_t vector, uint64_t error, uint64_t rip)
{
    /* COW/pager は native 側で解決される。出力の store 以外の障害を隠さない。 */
    return vector == 14 && (error & 2) && !(error & 16) &&
        rip == (uintptr_t)lpr_mincore_store_byte ?
        (uintptr_t)lpr_mincore_store_bad : 0;
}

int64_t lpr_linux_mincore(uint64_t address, uint64_t length, uint64_t vec)
{
    const uint64_t user_end = 0x0000800000000000ull;
    if (address & 4095) return -LPR_LINUX_EINVAL;
    /* Linux access_ok と同じ順序。加算前に検査し page 切上げの overflow も防ぐ。 */
    if (address > user_end || length > user_end - address)
        return -LPR_LINUX_ENOMEM;
    uint64_t pages = (length >> 12) + !!(length & 4095);
    if (vec > user_end || pages > user_end - vec) return -LPR_LINUX_EFAULT;
    /* The native low page is LPR's NOP sled, followed by its guard VMA.
     * The image contract reserves this region for the personality. Exposing
     * it as Linux mappings makes Mesa accept wl_egl_window.version=3 as a pointer,
     * then follow 0x9090909090909090 into Wayland. Zero-length queries still succeed. */
    if (pages && address < LPR_LOW_USER_MIN_VA) return -LPR_LINUX_ENOMEM;
    while (pages) {
        const uint64_t count = pages > 4096 ? 4096 : pages;
        /* Query the native VMA authority without issuing an advice operation:
         * even NORMAL runs MADVISE's global discard-retirement exit path.
         * VM_QUERY returns the containing OR NEXT VMA, so a gap must fail.
         * Permissions/residency are not coverage: PROT_NONE still qualifies.
         * No lock or borrowed VMA survives a query; concurrent unmap may make
         * the snapshot stale, just as after mincore returns on Linux. */
        const uint64_t end = address + (count << 12);
        for (uint64_t cursor = address; cursor < end;) {
            pacha_vm_mapping_info_t vm;
            if (lpr_pacha_syscall3(PACHAOS_SYSCALL_VM_QUERY, cursor,
                    (uintptr_t)&vm, sizeof(vm)) || vm.start > cursor ||
                    vm.size <= cursor - vm.start)
                return -LPR_LINUX_ENOMEM;
            const uint64_t remaining = vm.size - (cursor - vm.start);
            cursor += remaining < end - cursor ? remaining : end - cursor;
        }
        /* VM_QUERY has no residency bits. Keep mapped=1 without prefault;
         * consumers cannot use this approximation for cache accounting. */
        const int64_t status = lpr_mincore_store((void *)(uintptr_t)vec, count);
        if (status) return status;
        address += count << 12;
        vec += count;
        pages -= count;
    }
    return 0;
}
