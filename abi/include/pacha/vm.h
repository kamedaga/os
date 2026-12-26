#ifndef PACHA_ABI_VM_H
#define PACHA_ABI_VM_H
#include "base.h"
enum pacha_protection { PACHA_VM_READ = 1, PACHA_VM_WRITE = 2, PACHA_VM_EXEC = 4 };
/* FIXED・REPLACEは0番地も指定可能。HINTの0は自動配置で先頭ページを除く。 */
enum pacha_placement { PACHA_FIXED, PACHA_REPLACE, PACHA_HINT };
/* memory.mapのlistはmappingの列。匿名私有領域のsourceは−1。 */
struct pacha_mapping {
    uint64_t address, bytes, offset;
    uint32_t protection, ceiling, placement, private_copy;
    int32_t source;
    uint32_t reserved;
};
struct pacha_protect { struct pacha_range range; uint32_t protection, reserved; };
struct pacha_key { struct pacha_range range; uint64_t key; };
struct pacha_move { struct pacha_range range; uint64_t dest; };
struct pacha_region {
    uint64_t start, end, offset, id;
    uint32_t protection, ceiling, private_copy, resident, detached, key;
};
struct pacha_attachment { int32_t memory; uint32_t reserved; uint64_t offset, bytes, cookie; };
struct pacha_fault { uint64_t id, offset, bytes, cookie; };
/* SHAREは匿名の完全な1ページだけを共有する。どの別名の書込みも書戻し対象。 */
/* SHARE_BATCH の offset は供給元のバイト位置列を指す pacha_list のアドレス。
 * 要求位置から連続して共有できた枚数を返す。負の値なら何も共有していない。 */
enum pacha_supply_mode { PACHA_LOAN, PACHA_SHARE, PACHA_SHARE_BATCH };
struct pacha_supply { uint64_t id, offset; int32_t source; uint32_t mode; };
struct pacha_failure { uint64_t id; int32_t reason; uint32_t reserved; };
struct pacha_writeback { struct pacha_attachment target; struct pacha_range output; };
struct pacha_written { uint64_t id, count; };
struct pacha_saved { uint64_t id, success; };
struct pacha_page { uint64_t offset; uint8_t data[4096]; };
#endif
