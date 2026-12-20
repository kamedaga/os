#include "../core/api.h"
#include "x86_64/hardware.h"

/* 参加CPU数は初期Taskの公開前に確定する。APと共用する表は起動中に一度だけ構築する。 */
static struct buddy ram;
static struct vm_pool pool;
static struct factory root_factory;
static struct cpu cpus[MAX_CPUS];
static struct scheduler scheduler;
extern struct lock_context *cpu_locks(void);
static struct sys_runtime runtime;

/*@ assigns \nothing;
    ensures \result * sizeof(struct frame) + \result * PAGE_SIZE <= bytes;
    ensures (\result + 1) * (PAGE_SIZE + sizeof(struct frame)) > bytes;
*/
static uint64_t boot_capacity(uint64_t bytes)
{
    return bytes / (PAGE_SIZE + sizeof(struct frame));
}

int boot_core(uintptr_t direct, uint64_t first, uint64_t end, const uint64_t *root, uint32_t processors)
{
    /* 管理配列自身を空きページとして登録すると、最初の割当で配列が壊れる。
     * ページ表の直後を配列用に切り取り、残りだけをBuddyへ渡す。 */
    if (end <= first || (first | end) % PAGE_SIZE)
        return INVALID;
    uint64_t count = boot_capacity(end - first);
    const uint32_t reserve = 16;
    if (count <= reserve || count > UINT32_MAX)
        return LIMIT;
    uint64_t base = end - count * PAGE_SIZE;
    int error = buddy_init(&ram, (void *)(direct + base), base,
                           (struct frame *)(direct + first), count, reserve);
    if (error)
        return error;
    error = vm_pool_init(&pool, &ram);
    if (error)
        return error;
    pool.kernel_root = root;
    factory_root(&root_factory, (struct budget){(count - reserve) * PAGE_SIZE, count - reserve});
    if (!processors || processors > MAX_CPUS)
        return LIMIT;
    sched_init(&scheduler, cpus, processors);
    error = lock_init(cpu_locks);
    if (error)
        return error;
    return sys_init(&runtime, &pool, &scheduler);
}

struct sys_runtime *boot_runtime(void)
{
    return &runtime;
}

struct factory *boot_factory(void)
{
    return &root_factory;
}

int boot_add_ram(uintptr_t direct, uint64_t first, uint64_t end)
{
    /* 領域自身の先頭に管理情報を置く。予約領域やブート時の表を再登録しない。 */
    if (end <= first || end - first < 2 * PAGE_SIZE)
        return OK;
    uint64_t count = boot_capacity(end - first - sizeof(struct buddy));
    if (count > UINT32_MAX)
        return LIMIT;
    uint64_t base = end - count * PAGE_SIZE;
    struct buddy *area = (void *)(direct + first);
    int error = buddy_append(&ram, area, (void *)(direct + base), base, (struct frame *)(area + 1), count);
    if (!error) {
        root_factory.limit.pages += count;
        root_factory.limit.bytes += count * PAGE_SIZE;
    }
    return error;
}

uint64_t boot_free_pages(void)
{
    uint64_t pages = 0;
    for (struct buddy *b = &ram; b; b = b->next)
        pages += b->available[0];
    return pages;
}
