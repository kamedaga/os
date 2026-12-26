#ifndef PACHA_X86_HARDWARE_H
#define PACHA_X86_HARDWARE_H
#include <stdbool.h>
#include <stdint.h>

/* xAPICの物理宛先0xffは全CPU宛。添字とハードウェアのIDを混同しない。 */
#define MAX_CPUS 255
enum { IRQ_PIT = 0x40, IRQ_CLOCK = 0xe0, IPI_RESCHEDULE, IPI_TLB, IRQ_SPURIOUS = 0xff };
extern const uint8_t lapic_ids[MAX_CPUS];
extern const uintptr_t kernel_stacks[MAX_CPUS];

static inline void pause_cpu(void)
{
    __asm__ volatile("pause" ::: "memory");
}

static inline uint64_t ticks(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | lo;
}

_Noreturn void user_stop(int error);
void apic_init(uint32_t index);
const char *bsp_hardware(uintptr_t direct, uint64_t lapic, uint64_t hz, uint16_t pm_timer);
uint64_t rtc_timestamp(uint8_t mode, const uint8_t fields[6]);
uint32_t apic_countdown(uint64_t ns, uint64_t rate);
void clock_parameters(uint64_t *, uint64_t *);
uint64_t now(void);
void clock_enable(void);
void clock_arm(uint64_t deadline);
void send_ipi(uint32_t index, unsigned vector);
bool kernel_irq(uint64_t vector);
void ack_irq(unsigned vector);
void apic_route(uintptr_t address, uint32_t first, uint32_t gsi, uint32_t flags, uint8_t controller);
void pit_verify(void);
#endif
