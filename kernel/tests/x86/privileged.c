#include "paging.h"

extern uint64_t boot_root[];
static _Alignas(PAGE_SIZE) uint64_t root[512], pdpt[512], pd[512], pt[512];
static _Alignas(PAGE_SIZE) unsigned char a[PAGE_SIZE], b[PAGE_SIZE];

int paging_test(void)
{
    struct tlb_cpu cpu = {0};
    uint64_t cr3 = (uintptr_t)root;
    volatile unsigned char *alias = (void *)0x200000;
    root[0] = x86_pte((uintptr_t)pdpt, 0, true);
    pdpt[0] = x86_pte((uintptr_t)pd, 0, true);
    pd[0] = 0x83;
    pd[1] = x86_pte((uintptr_t)pt, 0, true);
    a[0] = 0x5a;
    b[0] = 0xa5;
    x86_store(pt, x86_pte((uintptr_t)a, VM_READ, false));
    if (x86_activate(&cpu, cr3, 1) || *alias != 0x5a)
        return 2;

    /* 同じ仮想番地の対応を二度変え、単一ページの無効化と空間単位の無効化を試す。 */
    x86_store(pt, x86_pte((uintptr_t)b, VM_READ, false));
    x86_invalidate((uintptr_t)alias);
    if (*alias != 0xa5)
        return 3;
    x86_store(pt, x86_pte((uintptr_t)a, VM_READ | VM_WRITE, false));
    if (x86_ack(&cpu, cr3, 2, 1) != CANCELLED || x86_synced(&cpu, 1, 2))
        return 4;
    if (x86_ack(&cpu, (uintptr_t)boot_root, 2, 2) != CANCELLED)
        return 5;
    if (x86_ack(&cpu, cr3, 2, 2) || !x86_synced(&cpu, 1, 2) || *alias != 0x5a)
        return 6;
    *alias = 37;
    if (x86_deactivate(&cpu, (uintptr_t)boot_root) || a[0] != 37)
        return 7;
    return 16;
}
