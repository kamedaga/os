#define _GNU_SOURCE
#include "virtual.h"
#include <string.h>
#include <stdlib.h>

/* Linux の USER_HZ は x86_64 では 100。集計は ns のまま行ってから丸める。 */
static void cpu_line(struct virtual_file *v, int cpu, const struct pacha_system_usage *usage)
{
    append_text(v, "cpu");
    if (cpu >= 0) append_text(v, "%d", cpu);
    append_text(v, " %lu 0 %lu %lu 0 %lu 0 0 0 0\n", usage->user_ns / 10000000,
                usage->kernel_ns / 10000000, usage->idle_ns / 10000000, usage->irq_ns / 10000000);
}

static int memory_info(struct virtual_file *v, const struct pacha_system_info *sys)
{
    struct pacha_system_usage usage;
    if (pacha_sys_system_usage((struct pacha_value){0}, &usage)) return -EIO;
    uint64_t kb = sys->page_bytes / 1024;
    /* キャッシュの回収可能量は所有するサーバーごとに異なる。ここでは
     * 直ちに通常割当できるページだけを Available の下限として示す。 */
    append_text(v, "MemTotal: %12lu kB\nMemFree: %13lu kB\nMemAvailable: %8lu kB\n",
                sys->pages * kb, usage.free_pages * kb, usage.free_pages * kb);
    append_text(v, "SwapTotal: 0 kB\nSwapFree: 0 kB\n");
    return v->error;
}

static void cpu_info(struct virtual_file *v, unsigned long count)
{
    unsigned a, b, c, d;
    char vendor[13] = {0}, model[49] = {0};
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0));
    memcpy(vendor, &b, 4);
    memcpy(vendor + 4, &d, 4);
    memcpy(vendor + 8, &c, 4);
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u));
    if (a >= 0x80000004u) {
        for (unsigned i = 0; i < 3; ++i) {
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000002u + i));
            unsigned part[] = {a, b, c, d};
            memcpy(model + i * 16, part, 16);
        }
    }
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    unsigned family = a >> 8 & 15, number = a >> 4 & 15;
    if (family == 6 || family == 15) number |= (a >> 12) & 0xf0;
    if (family == 15) family += (a >> 20) & 255;
    for (unsigned long i = 0; i < count; ++i) {
        append_text(v, "processor\t: %lu\nvendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\n"
                       "model name\t: %s\nstepping\t: %u\nflags\t\t:",
                    i, vendor, family, number, model, a & 15);
        static const struct { int bit; const char *name; } features[] = {
            {4,"tsc"}, {15,"cmov"}, {23,"mmx"}, {24,"fxsr"}, {25,"sse"}, {26,"sse2"},
            {32,"pni"}, {41,"ssse3"}, {45,"cx16"}, {51,"sse4_1"}, {52,"sse4_2"},
            {55,"popcnt"}, {57,"aes"}, {58,"xsave"}, {62,"rdrand"}, {63,"hypervisor"}
        };
        uint64_t bits = (uint64_t)c << 32 | d;
        for (size_t j = 0; j < sizeof features / sizeof *features; ++j)
            if (bits & (UINT64_C(1) << features[j].bit)) append_text(v, " %s", features[j].name);
        append_text(v, "\n\n");
    }
}

int statistics(struct virtual_file *v, const struct pacha_system_info *sys)
{
    if (!strcmp(v->path, "/proc/cpuinfo")) {
        cpu_info(v, sys->cpus);
        return v->error;
    }
    if (!strcmp(v->path, "/proc/meminfo")) return memory_info(v, sys);

    struct pacha_system_usage sum = {0};
    struct virtual_file *lines = calloc(1, sizeof *lines);
    if (!lines) return -ENOMEM;
    int stat = !strcmp(v->path, "/proc/stat");
    for (uint64_t i = 0; i < sys->cpus; ++i) {
        struct pacha_system_usage u;
        if (pacha_sys_system_usage((struct pacha_value){i}, &u)) {
            virtual_close(lines);
            return -EIO;
        }
        sum.user_ns += u.user_ns;
        sum.kernel_ns += u.kernel_ns;
        sum.idle_ns += u.idle_ns;
        sum.irq_ns += u.irq_ns;
        if (stat) cpu_line(lines, i, &u);
    }
    uint64_t now = monotonic_ns();
    if (lines->error) v->error = lines->error;
    else if (stat) {
        cpu_line(v, -1, &sum);
        append_bytes(v, lines->data, lines->size);
        struct pacha_time wall;
        if (!pacha_sys_time_read((struct pacha_value){PACHA_REALTIME}, &wall) && wall.ns >= now)
            append_text(v, "btime %lu\n", (wall.ns - now) / 1000000000);
    } else {
        uint64_t up = now / 10000000, idle = sum.idle_ns / 10000000;
        append_text(v, "%lu.%02lu %lu.%02lu\n", up / 100, up % 100, idle / 100, idle % 100);
    }
    virtual_close(lines);
    return v->error;
}
