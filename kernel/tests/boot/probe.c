#include "api.h"

extern struct sys_runtime *boot_runtime(void);
extern struct factory *boot_factory(void);
extern uint64_t boot_free_pages(void);
extern const char probe_instruction[];
static struct address_space test_space;
static bool armed;
#define PROBE_ADDRESS UINT64_C(0x200000)

bool probe_fault(uint64_t rip, uint64_t code, uint64_t address)
{
    if (!armed || rip != (uintptr_t)probe_instruction || code != 2 || address != PROBE_ADDRESS)
        return false;
    armed = false;
    uint64_t request;
    if (space_fault(&test_space, address, VM_WRITE, &request))
        return false;
    x86_invalidate(address);
    return true;
}

int probe_vm(uint64_t kernel_root)
{
    uint64_t before = boot_free_pages();
    struct tlb_cpu cpu;
    struct vm_region region = { .address = PROBE_ADDRESS, .length = PAGE_SIZE,
        .protection = VM_READ | VM_WRITE, .ceiling = VM_READ | VM_WRITE, .private = true };
    uint64_t va;
    if (space_create(&test_space, boot_runtime()->vm, boot_factory(), &cpu, 1, NULL) ||
        space_map(&test_space, &region, 1, &va) || space_enter(&test_space, 0))
        return IO;
    /* 実際の書込み命令から例外入口を通り、匿名ページの設置後に同じ命令へ戻る。 */
    armed = true;
    __asm__ volatile(".global probe_instruction\nprobe_instruction: movq $37, (%0)"
                     : : "r"(va) : "memory");
    if (armed || *(volatile uint64_t *)va != 37 ||
        space_leave(&test_space, 0, kernel_root) || space_destroy(&test_space))
        return IO;
    return before == boot_free_pages() ? OK : IO;
}
