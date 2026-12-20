#include "local.h"
#include "pci.h"

struct local locals[MAX_CPUS];
struct publication graph;
static _Alignas(64) struct participation members[MAX_CPUS];
static uint32_t common_mask;
static bool prepared, started;

extern void smp_ready(uint32_t count);

struct lock_context *cpu_locks(void)
{
    return &here()->normal;
}

static void install(uint32_t index)
{
    struct local *p = &locals[index];
    p->self = p;
    p->stack = kernel_stacks[index];
    p->cpu = &boot_runtime()->scheduler->cpus[index];
    uintptr_t base = (uintptr_t)p;
    __asm__ volatile("wrmsr" : : "c"(0xc0000101), "a"((uint32_t)base),
                     "d"((uint32_t)(base >> 32)) : "memory");
    __atomic_store_n(&p->ready, true, __ATOMIC_RELEASE);
}

/* BSPの時計とスケジューラが揃うまでは、AP自身のGDT・スタックだけを使う。
 * 全CPUの退避形式が一致する前にThreadを移動させてはならない。 */
_Noreturn void ap_online(uint32_t index, uint32_t mask)
{
    while (!__atomic_load_n(&prepared, __ATOMIC_ACQUIRE))
        pause_cpu();
    if (mask != common_mask || index >= boot_runtime()->scheduler->count)
        user_stop(INVALID);
    apic_init(index);
    install(index);
    while (!__atomic_load_n(&started, __ATOMIC_ACQUIRE))
        pause_cpu();
    schedule();
}

void join_processors(uint32_t mask)
{
    uint32_t count = boot_runtime()->scheduler->count;
    graph = (struct publication){ .members = members, .count = count };
    for (uint32_t i = 0; i < count; ++i)
        boot_runtime()->scheduler->cpus[i].kick = kick;
    common_mask = mask;
    install(0);
    __atomic_store_n(&prepared, true, __ATOMIC_RELEASE);
    uint64_t limit = now() + 3000000000;
    for (uint32_t i = 1; i < count; ++i) {
        while (!__atomic_load_n(&locals[i].ready, __ATOMIC_ACQUIRE)) {
            if (now() >= limit)
                user_stop(TIMEOUT);
            pause_cpu();
        }
    }
    smp_ready(count);
    __atomic_store_n(&started, true, __ATOMIC_RELEASE);
}

/* カーネル内でIFを立てるのは初期のIRQ確認、idle、TLB応答待ちだけ。
 * IRQ前半で中断元のロックを再取得せず、復帰後の通常処理が要求を再検査する。 */
bool kernel_irq(uint64_t vector)
{
    switch (vector) {
    case IRQ_PIT: case IRQ_CLOCK: case IPI_RESCHEDULE: case IPI_TLB: case IRQ_SPURIOUS:
        if (vector == IPI_TLB)
            here()->events |= TLB_INTERRUPT;
        if (vector == IPI_RESCHEDULE)
            here()->events |= RECEIVED_IPI;
        ack_irq(vector);
        return true;
    default:
        if (!pci_interrupt(vector))
            return false;
        ack_irq(vector);
        return true;
    }
}

void kick(struct cpu *dest)
{
    struct local *p = here();
    if (p->cpu != dest)
        p->kicks[dest->id / 64] |= UINT64_C(1) << (dest->id % 64);
}

/* キューの公開後にだけ送る。idleに入る直前や単独実行中のCPUにも通知し、
 * 同じ宛先への複数の要求は一回のキュー再検査にまとめる。 */
void flush_kicks(void)
{
    struct local *p = here();
    if (p->normal.top)
        user_stop(BUSY);
    for (unsigned i = 0; i < (graph.count + 63) / 64; ++i) {
        uint64_t bits = p->kicks[i];
        p->kicks[i] = 0;
        while (bits) {
            send_ipi(64 * i + __builtin_ctzll(bits), IPI_RESCHEDULE);
            bits &= bits - 1;
        }
    }
}
