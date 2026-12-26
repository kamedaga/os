#include <stdint.h>
#include <personality/linux_lpr.h>
#include <personality/zpoline.h>
#include <personality/zpoline_shim.h>

int64_t lpr_build_zpoline_page(uint8_t *page, uint64_t handler_va) {
    if (page == 0 || handler_va == 0) {
        return -PERSONALITY_STATUS_INVALID;
    }

    for (uint64_t i = 0; i < LPR_ZPOLINE_PAGE_SIZE; i++) {
        page[i] = LPR_ZPOLINE_NOP_BYTE;
    }

    lpr_write_zpoline_shim(page, handler_va);
    return PERSONALITY_STATUS_OK;
}

uint64_t lpr_zpoline_common_offset(void) {
    return LPR_ZPOLINE_SHIM_OFFSET;
}
