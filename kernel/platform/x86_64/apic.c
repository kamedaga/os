#include "hardware.h"
#include "pci.h"
#include "object.h"

/* xAPICは全CPUで同じ仮想番地を使うが、アクセス先は実行中のCPU自身。 */
enum {
    ID = 0x20, VERSION = 0x30, TPR = 0x80, EOI = 0xb0, SVR = 0xf0,
    ICR = 0x300, DEST = 0x310, TIMER = 0x320, LINT0 = 0x350, LINT1 = 0x360,
    ERROR = 0x370, INITIAL = 0x380, CURRENT = 0x390, DIVIDE = 0x3e0,
    MASK = 1 << 16, DELIVERY_PENDING = 1 << 12
};
static volatile uint32_t *local;
static uint64_t physical;
/* BSPが選び、preparedの公開後にAPも同じ方法でローカルAPICを扱う。
 * MADTと外部割込みの物理宛先は従来どおり8ビットに制限する。 */
static bool x2apic;
static uint64_t origin, ticks_per_ms, apic_per_ms;

static void out(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

static uint8_t in(uint16_t port)
{
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

static uint64_t msr(uint32_t id)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(id) : "memory");
    return (uint64_t)high << 32 | low;
}

static void set_msr(uint32_t id, uint64_t value)
{
    __asm__ volatile("wrmsr" : : "c"(id), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)) : "memory");
}

static uint32_t read_reg(unsigned offset)
{
    if (x2apic)
        return (uint32_t)msr(0x800 + offset / 16);
    return local[offset / 4];
}

static void write_reg(unsigned offset, uint32_t value)
{
    if (x2apic)
        set_msr(0x800 + offset / 16, value);
    else
        local[offset / 4] = value;
}

void apic_init(uint32_t index)
{
    uint64_t base = msr(0x1b);
    /* APIC_BASEの有効ビットとアドレス、PATのUC属性をMMIO参照前に検査する。 */
    if ((base & 0xc00) != 0x800 ||
        (base & ~UINT64_C(4095)) != physical ||
        ((msr(0x277) >> 24) & 255) != 0)
        user_stop(INVALID);
    if (local[ID / 4] >> 24 != lapic_ids[index] || ((local[VERSION / 4] >> 16) & 255) < 3)
        user_stop(IO);
    /* 切替前のAPでは、BSPの選択にかかわらず上の検査にMMIOを使う。
     * 有効化後はMMIOを参照できないので、以降のアクセスはヘルパーに限る。 */
    uint32_t leaf = 1, features;
    __asm__ volatile("cpuid" : "+a"(leaf), "=c"(features) : : "ebx", "edx");
    bool supported = (features & (1u << 21)) != 0;
    if (!index)
        x2apic = supported;
    if (x2apic) {
        if (!supported)
            user_stop(INVALID);
        set_msr(0x1b, base | 0x400);
        if (read_reg(ID) != lapic_ids[index])
            user_stop(INVALID);
    }
    write_reg(TPR, 0);
    write_reg(LINT0, MASK);
    write_reg(LINT1, MASK);
    write_reg(ERROR, MASK);
    write_reg(SVR, 0x100 | IRQ_SPURIOUS);
    write_reg(TIMER, MASK | IRQ_CLOCK);
    write_reg(INITIAL, 0);
    write_reg(DIVIDE, 3); /* バス周波数を16分周してワンショットの範囲を広げる。 */
}

static bool sample_pit(void);
static bool sample_tsc(uint64_t hz);
static bool sample_pm(uint16_t port);

const char *bsp_hardware(uintptr_t direct, uint64_t lapic, uint64_t hz, uint16_t pm_timer)
{
    out(0x21, 0xff);
    out(0xa1, 0xff);
    physical = lapic;
    local = (volatile uint32_t *)(direct + lapic);
    apic_init(0);
    if (hz && sample_tsc(hz))
        return "CPUID.15h";
    if (pm_timer && sample_pm(pm_timer))
        return "ACPI PM timer";
    if (sample_pit())
        return "PIT channel 2";
    user_stop(IO);
}

/* 初期設定中はBSPだけがIOREGSELを持つ。起動後に変更するPCIの各線については
 * どのIOAPICのどの入力かを保持し、PIC側の番号と区別する。 */
static struct {
    volatile uint32_t *io;
    unsigned slot;
    uint8_t controller;
} pins[256];
static bool selecting;
static volatile uint32_t *pit_io;
static unsigned pit_slot;
static uint32_t pit_flags;
static bool pit_seen;

static void route_write(volatile uint32_t *io, unsigned slot, uint32_t value)
{
    io[0] = slot;
    io[4] = value;
}

void apic_route(uintptr_t address, uint32_t first, uint32_t gsi, uint32_t flags, uint8_t controller)
{
    volatile uint32_t *io = (volatile uint32_t *)address;
    io[0] = 1;
    unsigned last = (io[4] >> 16) & 255;
    if (last > 119 || first > UINT32_MAX - last)
        user_stop(INVALID);
    for (unsigned i = 0; i <= last; ++i) {
        unsigned slot = 0x10 + 2 * i;
        route_write(io, slot, MASK | IRQ_PIT);
        /* IRQ0用のGSIはPCIへ委譲しない。IRQ0の配送確認は試験時だけ行う。 */
        if (first + i >= 16 && first + i <= UINT8_MAX && first + i != gsi) {
            unsigned pin = first + i;
            if (pins[pin].io)
                user_stop(INVALID);
            pins[pin].io = io;
            pins[pin].slot = slot;
            pins[pin].controller = controller;
        }
        if (first + i == gsi) {
            if (pit_io)
                user_stop(INVALID);
            pit_io = io;
            pit_slot = slot;
            pit_flags = flags | IRQ_PIT;
            route_write(io, slot + 1, (uint32_t)lapic_ids[0] << 24);
        }
    }
}

uint32_t ioapic_source(uint64_t address, uint8_t gsi)
{
    return pins[gsi].io ? dmar_io_source(address, pins[gsi].controller) : UINT32_MAX;
}

bool ioapic_pci(unsigned gsi, unsigned vector, enum pin_action action)
{
    if (gsi < 16 || gsi > UINT8_MAX || !pins[gsi].io)
        return false;
    uint32_t dest = 0;
    if (action == PIN_ROUTE && !remap_destination(vector - PCI_VECTOR, &dest))
        return false;
    volatile uint32_t *io = pins[gsi].io;
    unsigned slot = pins[gsi].slot;
    /* IOREGSELは同じコントローラの全入力で共用する。前半と設定側が共にIF=0で
     * この短いレジスタ操作だけを排他し、保持中に他の排他や応答を待たない。 */
    while (__atomic_test_and_set(&selecting, __ATOMIC_ACQUIRE))
        pause_cpu();
    io[0] = slot;
    if (action == PIN_MASK) {
        io[4] |= MASK;
    } else if (action == PIN_ROUTE) {
        route_write(io, slot + 1, dest);
        route_write(io, slot, (1 << 15) | (1 << 13) | vector);
    }
    uint32_t value = io[4];
    __atomic_clear(&selecting, __ATOMIC_RELEASE);
    /* Delivery StatusとRemote IRRが残る間は、旧経路に対する配送かEOIが未完了。 */
    if (action == PIN_DRAINED)
        return (value & (MASK | (1 << 12) | (1 << 14))) == MASK;
    return ((value & MASK) != 0) == (action == PIN_MASK);
}

bool apic_pending(unsigned vector)
{
    unsigned offset = (vector / 32) * 16;
    return (read_reg(0x200 + offset) | read_reg(0x100 + offset)) & (1u << (vector & 31));
}

void ack_irq(unsigned vector)
{
    if (vector == IRQ_SPURIOUS)
        return;
    if (vector == IRQ_PIT)
        __atomic_store_n(&pit_seen, true, __ATOMIC_RELEASE);
    write_reg(EOI, 0);
}

void pit_verify(void)
{
    if (!pit_io)
        user_stop(INVALID);
    /* PITチャネル0を単発にし、MADTが指定したGSIで実際の外部割込みを確認する。
     * 以後の期限はCPU別タイマーが担当するため、検査後は経路を再びマスクする。 */
    out(0x43, 0x30);
    out(0x40, (uint8_t)11932);
    out(0x40, (uint8_t)(11932 >> 8));
    route_write(pit_io, pit_slot, pit_flags);
    uint64_t until = now() + 500000000;
    __asm__ volatile("sti" ::: "memory");
    while (!__atomic_load_n(&pit_seen, __ATOMIC_ACQUIRE) && now() < until)
        pause_cpu();
    __asm__ volatile("cli" ::: "memory");
    route_write(pit_io, pit_slot, pit_flags | MASK);
    if (!__atomic_load_n(&pit_seen, __ATOMIC_ACQUIRE))
        user_stop(TIMEOUT);
}

void send_ipi(uint32_t index, unsigned vector)
{
    if (x2apic) {
        /* x2APICのWRMSRは通常の直列化を保証しない。キューや退去要求の
         * 公開を済ませてから宛先とベクトルを一回のICR書込みで送る。 */
        __asm__ volatile("mfence; lfence" ::: "memory");
        set_msr(0x800 + ICR / 16, ((uint64_t)lapic_ids[index] << 32) | vector | (1 << 14));
        return;
    }
    /* ICR上位を書き換える前に前回の送出を確認する。送出完了は受信確認ではない。 */
    if (read_reg(ICR) & DELIVERY_PENDING) {
        uint64_t until = now() + 500000000;
        do {
            if (now() >= until)
                user_stop(TIMEOUT);
            pause_cpu();
        } while (read_reg(ICR) & DELIVERY_PENDING);
    }
    write_reg(DEST, (uint32_t)lapic_ids[index] << 24);
    write_reg(ICR, vector | (1 << 14));
}

/* どの基準でもTSCと16分周後のAPICを同じ区間で測る。待ちが延びても
 * 経過したTSCから換算し、停止または飽和したAPICの結果を採用しない。 */
static bool sample_end(uint64_t start, uint64_t rate)
{
    origin = ticks();
    uint32_t remaining = read_reg(CURRENT);
    write_reg(INITIAL, 0);
    if (!remaining || remaining == UINT32_MAX || origin <= start || !rate || rate > UINT32_MAX)
        return false;
    apic_per_ms = (UINT32_MAX - remaining) * rate / (origin - start);
    if (!apic_per_ms || apic_per_ms > UINT32_MAX)
        return false;
    /* APの起動失敗でも診断を出す。較正の再試行中に途中の起点を読ませない。 */
    __atomic_store_n(&ticks_per_ms, rate, __ATOMIC_RELEASE);
    return true;
}

static bool sample_tsc(uint64_t hz)
{
    uint64_t rate = hz / 1000;
    if (!rate || rate > UINT32_MAX)
        return false;
    write_reg(INITIAL, UINT32_MAX);
    uint64_t start = ticks();
    unsigned left = 10000000;
    while (ticks() - start < rate * 10 && --left)
        pause_cpu();
    return sample_end(start, left ? rate : 0);
}

static uint32_t pm_read(uint16_t port)
{
    uint32_t value;
    __asm__ volatile("inl %w1, %0" : "=a"(value) : "d"(port) : "memory");
    return value;
}

static bool sample_pm(uint16_t port)
{
    /* PMタイマーは3,579,545Hz。24ビット機でも10msの間に起きる折返しは
     * 高々1回。異常な飛びや停止を検出した場合はこの基準を使わない。 */
    write_reg(INITIAL, UINT32_MAX);
    uint64_t start = ticks();
    uint32_t first = pm_read(port), elapsed;
    unsigned left = 1000000;
    do {
        elapsed = (pm_read(port) - first) & 0xffffff;
    } while (elapsed < 35795 && --left);
    uint64_t cycles = ticks() - start;
    bool valid = left && elapsed < 0x800000 && cycles <= UINT64_MAX / 3579545;
    return sample_end(start, valid ? cycles * 3579545 / elapsed / 1000 : 0);
}

static bool sample_pit(void)
{
    /* PITを残す機種だけの最終代替。ポートが未実装で全ビットが立つ場合に
     * チャネル2の計数完了と誤認しない。 */
    uint8_t old = in(0x61);
    if (old == 0xff)
        return false;
    out(0x61, old & ~3);
    out(0x43, 0xb0);
    out(0x42, (uint8_t)11932);
    out(0x42, (uint8_t)(11932 >> 8));
    write_reg(INITIAL, UINT32_MAX);
    uint64_t start = ticks();
    out(0x61, (old & ~2) | 1);
    unsigned left = 10000000;
    while (!(in(0x61) & 32) && --left)
        pause_cpu();
    bool ok = sample_end(start, left ? (ticks() - start) / 10 : 0);
    out(0x61, old);
    return ok;
}

void clock_parameters(uint64_t *start, uint64_t *rate)
{
    *start = origin;
    *rate = ticks_per_ms;
}

/* now()自身の異常を報告する経路からも呼ぶ。未較正やTSCの逆行で再帰させない。 */
uint64_t log_milliseconds(void)
{
    uint64_t rate = __atomic_load_n(&ticks_per_ms, __ATOMIC_ACQUIRE);
    if (!rate)
        return 0;
    uint64_t t = ticks();
    return t < origin ? 0 : (t - origin) / rate;
}

uint64_t now(void)
{
    uint64_t t = ticks();
    if (t < origin)
        user_stop(IO);
    uint64_t delta = t - origin;
    return delta / ticks_per_ms * 1000000 + delta % ticks_per_ms * 1000000 / ticks_per_ms;
}

/* 校正中はマスクし、以後はCPUごとに同じ割込みベクトルを使い続ける。 */
void clock_enable(void)
{
    write_reg(TIMER, IRQ_CLOCK);
}

void clock_arm(uint64_t deadline)
{
    if (deadline == UINT64_MAX) {
        write_reg(INITIAL, 0);
        return;
    }
    uint64_t time = now();
    uint64_t ns = deadline > time ? deadline - time : 1;
    uint32_t count = apic_countdown(ns, apic_per_ms);
    write_reg(INITIAL, count);
}
