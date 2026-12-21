#ifndef PACHA_ABI_VM_H
#define PACHA_ABI_VM_H
#include "base.h"
enum pacha_protection { PACHA_VM_READ = 1, PACHA_VM_WRITE = 2, PACHA_VM_EXEC = 4 };
enum pacha_placement { PACHA_FIXED, PACHA_REPLACE, PACHA_HINT };
/* memory.mapのlistはmappingの列。匿名私有領域のsourceは−1。 */
struct pacha_mapping {
    uint64_t address, bytes, offset;
    uint32_t protection, ceiling, placement, private_copy;
    int32_t source;
    uint32_t reserved;
};
struct pacha_protect { struct pacha_range range; uint32_t protection, reserved; };
struct pacha_move { struct pacha_range range; uint64_t dest; };
struct pacha_region {
    uint64_t start, end, offset, id;
    uint32_t protection, ceiling, private_copy, resident, detached, reserved;
};
struct pacha_attachment { int32_t memory; uint32_t reserved; uint64_t offset, bytes, cookie; };
struct pacha_fault { uint64_t id, offset, bytes, cookie; };
/* SHAREは匿名の完全な1ページだけを共有する。どの別名の書込みも書戻し対象。 */
enum pacha_supply_mode { PACHA_LOAN, PACHA_SHARE };
struct pacha_supply { uint64_t id, offset; int32_t source; uint32_t mode; };
struct pacha_failure { uint64_t id; int32_t reason; uint32_t reserved; };
struct pacha_writeback { struct pacha_attachment target; struct pacha_range output; };
struct pacha_written { uint64_t id, count; };
struct pacha_saved { uint64_t id, success; };
struct pacha_page { uint64_t offset; uint8_t data[4096]; };
#endif
