#ifndef PACHA_PAGING_H
#define PACHA_PAGING_H
#include "pages.h"

/* x86_64の下位半分を利用者用とする。0番ページは常に空ける。 */
#define USER_END (UINT64_C(1) << 47)
enum protection { VM_READ = 1, VM_WRITE = 2, VM_EXEC = 4 };

struct tlb_cpu {
    uint64_t acknowledged;
    bool active;
};

/* platform/paging.zig と共有する内部境界。上位の権限は常に葉で絞る。 */
uint64_t x86_pte(uint64_t physical, unsigned protection, bool branch);
uint64_t x86_mmio_pte(uint64_t physical, unsigned protection);
void x86_store(uint64_t *entry, uint64_t value);
int x86_translate(const uint64_t *root, const struct buddy *, uint64_t va, unsigned access, uint64_t *out);
int x86_activate(struct tlb_cpu *, uint64_t root, uint64_t epoch);
int x86_deactivate(struct tlb_cpu *, uint64_t replacement);
int x86_ack(struct tlb_cpu *, uint64_t root, uint64_t current, uint64_t received);
bool x86_synced(const struct tlb_cpu *, uint32_t count, uint64_t epoch);
void x86_invalidate(uint64_t address);
#endif
