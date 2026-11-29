#include "../lpr_filed_internal.h"
#include "../lpr_isolation.h"
#include "maps.h"

typedef struct lpr_cpuid_result {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
} lpr_cpuid_result_t;

typedef struct lpr_cpuid_flag {
    uint32_t mask;
    char name[24];
} lpr_cpuid_flag_t;

enum {
    /* The complete supported flag vocabulary plus every field at its maximum
     * decimal width is 746 bytes.  Keep one bounded record with explicit
     * headroom rather than issuing dozens of partial snapshot writes. */
    LPR_PROC_CPU_RECORD_BYTES = 1024u,
};

typedef struct lpr_proc_buffer {
    char bytes[LPR_PROC_CPU_RECORD_BYTES];
    uint64_t length;
} lpr_proc_buffer_t;

static lpr_cpuid_result_t lpr_cpuid(uint32_t leaf, uint32_t subleaf)
{
    lpr_cpuid_result_t result;
    __asm__ volatile(
        "cpuid"
        : "=a"(result.eax), "=b"(result.ebx),
          "=c"(result.ecx), "=d"(result.edx)
        : "a"(leaf), "c"(subleaf));
    return result;
}

static int64_t lpr_proc_write_all(uint64_t fd, const void *buffer, uint64_t length, unsigned *wait_not_ready __attribute__((unused)))
{
    const uint8_t *bytes = (const uint8_t *)buffer;
    uint64_t written = 0;
    while (written < length) {
        const int64_t status = lpr_linux_write(
            fd,
            (uint64_t)(uintptr_t)(bytes + written),
            length - written, wait_not_ready);
        if (status < 0) return status;
        if (status == 0) return -LPR_LINUX_EIO;
        written += (uint64_t)status;
    }
    return 0;
}

static int64_t lpr_proc_write_string(uint64_t fd, const char *string, unsigned *wait_not_ready __attribute__((unused)))
{
    return lpr_proc_write_all(fd, string, (uint64_t)lpr_strlen(string), wait_not_ready);
}

static uint64_t lpr_proc_format_u64(char *buffer, uint64_t value)
{
    char reverse[24];
    uint64_t count = 0;
    do {
        reverse[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0 && count < sizeof(reverse));
    for (uint64_t i = 0; i < count; ++i) {
        buffer[i] = reverse[count - i - 1u];
    }
    return count;
}

static int64_t lpr_proc_buffer_append(
    lpr_proc_buffer_t *buffer,
    const void *data,
    uint64_t length)
{
    if (buffer == 0 || (data == 0 && length != 0)) {
        return -LPR_LINUX_EFAULT;
    }
    if (length > sizeof(buffer->bytes) - buffer->length) {
        return -LPR_LINUX_EOVERFLOW;
    }
    if (length != 0) {
        lpr_memcpy(buffer->bytes + buffer->length, data, (size_t)length);
        buffer->length += length;
    }
    return 0;
}

static int64_t lpr_proc_buffer_append_string(
    lpr_proc_buffer_t *buffer,
    const char *string)
{
    if (string == 0) return -LPR_LINUX_EFAULT;
    return lpr_proc_buffer_append(buffer, string, (uint64_t)lpr_strlen(string));
}

static int64_t lpr_proc_buffer_append_u64(
    lpr_proc_buffer_t *buffer,
    uint64_t value)
{
    char digits[24];
    const uint64_t length = lpr_proc_format_u64(digits, value);
    return lpr_proc_buffer_append(buffer, digits, length);
}

static int64_t lpr_proc_buffer_append_field_u64(
    lpr_proc_buffer_t *buffer,
    const char *name,
    uint64_t value,
    const char *suffix)
{
    int64_t status = lpr_proc_buffer_append_string(buffer, name);
    if (status == 0) status = lpr_proc_buffer_append_u64(buffer, value);
    if (status == 0) status = lpr_proc_buffer_append_string(buffer, suffix);
    return status;
}

static int64_t lpr_proc_write_u64(uint64_t fd, uint64_t value, unsigned *wait_not_ready __attribute__((unused)))
{
    char buffer[24];
    const uint64_t length = lpr_proc_format_u64(buffer, value);
    return lpr_proc_write_all(fd, buffer, length, wait_not_ready);
}

static int64_t lpr_proc_write_field_u64(
    uint64_t fd,
    const char *name,
    uint64_t value,
    const char *suffix, unsigned *wait_not_ready __attribute__((unused)))
{
    int64_t status = lpr_proc_write_string(fd, name, wait_not_ready);
    if (status == 0) status = lpr_proc_write_u64(fd, value, wait_not_ready);
    if (status == 0) status = lpr_proc_write_string(fd, suffix, wait_not_ready);
    return status;
}

static int64_t lpr_proc_snapshot_create(const char *name, uint64_t flags)
{
    const uint64_t known_flags =
        LPR_LINUX_O_ACCMODE |
        LPR_LINUX_O_NONBLOCK |
        LPR_LINUX_O_NOCTTY |
        LPR_LINUX_O_LARGEFILE |
        LPR_LINUX_O_CLOEXEC |
        LPR_LINUX_O_NOFOLLOW |
        LPR_LINUX_O_PATH;
    if ((flags & ~known_flags) != 0) return -LPR_LINUX_EINVAL;
    if ((flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_RDONLY) {
        return -LPR_LINUX_EACCES;
    }
    return lpr_linux_memfd_create(
        (uint64_t)(uintptr_t)name,
        LPR_LINUX_MFD_ALLOW_SEALING);
}

static uint32_t lpr_proc_snapshot_identity(const char *path);

static int64_t lpr_proc_snapshot_finish(
    uint64_t staging_fd,
    const char *path,
    uint64_t flags)
{
    int64_t status = lpr_linux_lseek(staging_fd, 0, 0);
    if (status < 0) {
        (void)lpr_linux_close(staging_fd);
        return status;
    }
    status = lpr_linux_fcntl(
        staging_fd,
        LPR_LINUX_F_ADD_SEALS,
        LPR_LINUX_F_SEAL_SEAL |
            LPR_LINUX_F_SEAL_SHRINK |
            LPR_LINUX_F_SEAL_GROW |
            LPR_LINUX_F_SEAL_WRITE);
    if (status != 0) {
        (void)lpr_linux_close(staging_fd);
        return status;
    }

    const lpr_filed_backend_t *staging = lpr_filed_backend(staging_fd);
    if (staging == 0) {
        (void)lpr_linux_close(staging_fd);
        return -LPR_LINUX_EIO;
    }
    const uint8_t seal_state = staging->reserved1;
    uint64_t handle = 0;
    status = lpr_filed_dup_handle(
        staging->handle,
        (flags & LPR_LINUX_O_CLOEXEC) != 0 ? FILED_FD_CLOEXEC : 0,
        &handle);
    if (status != 0) {
        (void)lpr_linux_close(staging_fd);
        return status;
    }
    const int fd = lpr_fd_alloc(handle, flags);
    if (fd < 0) {
        (void)lpr_filed_close_handle(handle);
        (void)lpr_linux_close(staging_fd);
        return fd;
    }
    lpr_filed_backend_t *snapshot = lpr_filed_backend((uint64_t)(uint32_t)fd);
    if (snapshot == 0) {
        (void)lpr_linux_close((uint64_t)(uint32_t)fd);
        (void)lpr_linux_close(staging_fd);
        return -LPR_LINUX_EIO;
    }
    snapshot->reserved1 = seal_state;
    snapshot->mode = LPR_LINUX_S_IFREG | 0600u;
    snapshot->reserved2 |= lpr_proc_snapshot_identity(path);
    (void)lpr_linux_close(staging_fd);
    return fd;
}

static void lpr_cpuid_vendor(char out[13], const lpr_cpuid_result_t *leaf0)
{
    lpr_memcpy(out + 0, &leaf0->ebx, 4);
    lpr_memcpy(out + 4, &leaf0->edx, 4);
    lpr_memcpy(out + 8, &leaf0->ecx, 4);
    out[12] = '\0';
}

static void lpr_cpuid_brand(char out[49])
{
    lpr_memset(out, 0, 49);
    const lpr_cpuid_result_t max_extended = lpr_cpuid(0x80000000u, 0);
    if (max_extended.eax < 0x80000004u) {
        lpr_memcpy(out, "Unknown x86_64 CPU", 19);
        return;
    }
    for (uint32_t leaf = 0; leaf < 3; ++leaf) {
        const lpr_cpuid_result_t part = lpr_cpuid(0x80000002u + leaf, 0);
        lpr_memcpy(out + leaf * 16u + 0u, &part.eax, 4);
        lpr_memcpy(out + leaf * 16u + 4u, &part.ebx, 4);
        lpr_memcpy(out + leaf * 16u + 8u, &part.ecx, 4);
        lpr_memcpy(out + leaf * 16u + 12u, &part.edx, 4);
    }
    uint64_t start = 0;
    while (start < 48u && out[start] == ' ') ++start;
    uint64_t end = 48;
    while (end > start && (out[end - 1u] == ' ' || out[end - 1u] == '\0')) --end;
    if (start != 0 && end > start) {
        lpr_memmove(out, out + start, (size_t)(end - start));
    }
    out[end - start] = '\0';
}

static int64_t lpr_proc_buffer_append_flag_word(
    lpr_proc_buffer_t *buffer,
    uint32_t word,
    const lpr_cpuid_flag_t *flags,
    uint64_t flag_count)
{
    for (uint64_t i = 0; i < flag_count; ++i) {
        if ((word & flags[i].mask) == 0) continue;
        int64_t status = lpr_proc_buffer_append_string(buffer, " ");
        if (status == 0) {
            status = lpr_proc_buffer_append_string(buffer, flags[i].name);
        }
        if (status != 0) return status;
    }
    return 0;
}

static int64_t lpr_proc_buffer_append_cpu_flags(
    lpr_proc_buffer_t *buffer,
    const lpr_cpuid_result_t *leaf1,
    const lpr_cpuid_result_t *leaf7,
    const lpr_cpuid_result_t *extended1)
{
    static const lpr_cpuid_flag_t leaf1_edx[] = {
        { 1u << 0, "fpu" }, { 1u << 1, "vme" }, { 1u << 2, "de" },
        { 1u << 3, "pse" }, { 1u << 4, "tsc" }, { 1u << 5, "msr" },
        { 1u << 6, "pae" }, { 1u << 7, "mce" }, { 1u << 8, "cx8" },
        { 1u << 9, "apic" }, { 1u << 11, "sep" }, { 1u << 12, "mtrr" },
        { 1u << 13, "pge" }, { 1u << 14, "mca" }, { 1u << 15, "cmov" },
        { 1u << 16, "pat" }, { 1u << 17, "pse36" }, { 1u << 19, "clflush" },
        { 1u << 23, "mmx" }, { 1u << 24, "fxsr" }, { 1u << 25, "sse" },
        { 1u << 26, "sse2" }, { 1u << 28, "ht" },
    };
    static const lpr_cpuid_flag_t leaf1_ecx[] = {
        { 1u << 0, "pni" }, { 1u << 1, "pclmulqdq" },
        { 1u << 3, "monitor" }, { 1u << 5, "vmx" }, { 1u << 6, "smx" },
        { 1u << 7, "est" }, { 1u << 9, "ssse3" }, { 1u << 12, "fma" },
        { 1u << 13, "cx16" }, { 1u << 17, "pcid" },
        { 1u << 19, "sse4_1" }, { 1u << 20, "sse4_2" },
        { 1u << 21, "x2apic" }, { 1u << 22, "movbe" },
        { 1u << 23, "popcnt" }, { 1u << 24, "tsc_deadline_timer" },
        { 1u << 25, "aes" }, { 1u << 26, "xsave" },
        { 1u << 27, "osxsave" }, { 1u << 28, "avx" },
        { 1u << 29, "f16c" }, { 1u << 30, "rdrand" },
        { 1u << 31, "hypervisor" },
    };
    static const lpr_cpuid_flag_t leaf7_ebx[] = {
        { 1u << 0, "fsgsbase" }, { 1u << 3, "bmi1" },
        { 1u << 5, "avx2" }, { 1u << 7, "smep" }, { 1u << 8, "bmi2" },
        { 1u << 9, "erms" }, { 1u << 10, "invpcid" },
        { 1u << 16, "avx512f" }, { 1u << 17, "avx512dq" },
        { 1u << 18, "rdseed" }, { 1u << 19, "adx" },
        { 1u << 20, "smap" }, { 1u << 23, "clflushopt" },
        { 1u << 24, "clwb" }, { 1u << 29, "sha_ni" },
        { 1u << 30, "avx512bw" }, { 1u << 31, "avx512vl" },
    };
    static const lpr_cpuid_flag_t extended_edx[] = {
        { 1u << 11, "syscall" }, { 1u << 20, "nx" },
        { 1u << 26, "pdpe1gb" }, { 1u << 27, "rdtscp" },
        { 1u << 29, "lm" },
    };
    static const lpr_cpuid_flag_t extended_ecx[] = {
        { 1u << 0, "lahf_lm" }, { 1u << 2, "svm" },
        { 1u << 5, "abm" }, { 1u << 6, "sse4a" },
        { 1u << 8, "3dnowprefetch" }, { 1u << 11, "xop" },
        { 1u << 16, "fma4" }, { 1u << 21, "tbm" },
        { 1u << 22, "topoext" },
    };

    int64_t status = lpr_proc_buffer_append_string(buffer, "flags\t\t:");
    if (status == 0) status = lpr_proc_buffer_append_flag_word(
        buffer, leaf1->edx, leaf1_edx, sizeof(leaf1_edx) / sizeof(leaf1_edx[0]));
    if (status == 0) status = lpr_proc_buffer_append_flag_word(
        buffer, leaf1->ecx, leaf1_ecx, sizeof(leaf1_ecx) / sizeof(leaf1_ecx[0]));
    if (status == 0) status = lpr_proc_buffer_append_flag_word(
        buffer, leaf7->ebx, leaf7_ebx, sizeof(leaf7_ebx) / sizeof(leaf7_ebx[0]));
    if (status == 0) status = lpr_proc_buffer_append_flag_word(
        buffer, extended1->edx, extended_edx,
        sizeof(extended_edx) / sizeof(extended_edx[0]));
    if (status == 0) status = lpr_proc_buffer_append_flag_word(
        buffer, extended1->ecx, extended_ecx,
        sizeof(extended_ecx) / sizeof(extended_ecx[0]));
    if (status == 0) status = lpr_proc_buffer_append_string(buffer, "\n\n");
    return status;
}

static int64_t lpr_proc_write_cpuinfo(uint64_t fd, unsigned *wait_not_ready __attribute__((unused)))
{
    pachaos_system_info_t system_info;
    lpr_memset(&system_info, 0, sizeof(system_info));
    int64_t status = lpr_pacha_syscall1(
        PACHAOS_SYSCALL_SYSTEM_INFO,
        (uint64_t)(uintptr_t)&system_info);
    if (status != 0) {
        return lpr_pacha_status_to_errno(status);
    }
    const lpr_cpuid_result_t leaf0 = lpr_cpuid(0, 0);
    lpr_cpuid_result_t leaf1;
    lpr_cpuid_result_t leaf7;
    lpr_cpuid_result_t extended1;
    lpr_memset(&leaf1, 0, sizeof(leaf1));
    lpr_memset(&leaf7, 0, sizeof(leaf7));
    lpr_memset(&extended1, 0, sizeof(extended1));
    if (leaf0.eax >= 1u) leaf1 = lpr_cpuid(1, 0);
    if (leaf0.eax >= 7u) leaf7 = lpr_cpuid(7, 0);
    const lpr_cpuid_result_t max_extended = lpr_cpuid(0x80000000u, 0);
    if (max_extended.eax >= 0x80000001u) {
        extended1 = lpr_cpuid(0x80000001u, 0);
    }
    char vendor[13];
    char brand[49];
    lpr_cpuid_vendor(vendor, &leaf0);
    lpr_cpuid_brand(brand);
    uint64_t family = (leaf1.eax >> 8u) & 0x0fu;
    uint64_t model = (leaf1.eax >> 4u) & 0x0fu;
    const uint64_t stepping = leaf1.eax & 0x0fu;
    const uint64_t extended_family = (leaf1.eax >> 20u) & 0xffu;
    const uint64_t extended_model = (leaf1.eax >> 16u) & 0x0fu;
    if (family == 0x0fu) family += extended_family;
    if (family == 0x06u || family == 0x0fu) model += extended_model << 4u;

    uint64_t cpu_count = system_info.online_cpu_count;
    if (cpu_count == 0) cpu_count = 1;
    for (uint64_t cpu = 0; cpu < cpu_count; ++cpu) {
        lpr_proc_buffer_t record;
        lpr_memset(&record, 0, sizeof(record));
        status = lpr_proc_buffer_append_field_u64(
            &record, "processor\t: ", cpu, "\n");
        if (status == 0) status = lpr_proc_buffer_append_string(&record, "vendor_id\t: ");
        if (status == 0) status = lpr_proc_buffer_append_string(&record, vendor);
        if (status == 0) status = lpr_proc_buffer_append_string(&record, "\n");
        if (status == 0) status = lpr_proc_buffer_append_field_u64(
            &record, "cpu family\t: ", family, "\n");
        if (status == 0) status = lpr_proc_buffer_append_field_u64(
            &record, "model\t\t: ", model, "\n");
        if (status == 0) status = lpr_proc_buffer_append_string(&record, "model name\t: ");
        if (status == 0) status = lpr_proc_buffer_append_string(&record, brand);
        if (status == 0) status = lpr_proc_buffer_append_string(&record, "\n");
        if (status == 0) status = lpr_proc_buffer_append_field_u64(
            &record, "stepping\t: ", stepping, "\n");
        if (status == 0) status = lpr_proc_buffer_append_field_u64(
            &record, "siblings\t: ", cpu_count, "\n");
        if (status == 0) status = lpr_proc_buffer_append_field_u64(
            &record, "cpu cores\t: ", cpu_count, "\n");
        if (status == 0) status = lpr_proc_buffer_append_cpu_flags(
            &record, &leaf1, &leaf7, &extended1);
        if (status != 0) return status;
        status = lpr_proc_write_all(fd, record.bytes, record.length, wait_not_ready);
        if (status != 0) return status;
    }
    return 0;
}

static int64_t lpr_proc_write_meminfo(uint64_t fd, unsigned *wait_not_ready __attribute__((unused)))
{
    pachaos_system_info_t system_info;
    lpr_memset(&system_info, 0, sizeof(system_info));
    const int64_t raw_status = lpr_pacha_syscall1(
        PACHAOS_SYSCALL_SYSTEM_INFO,
        (uint64_t)(uintptr_t)&system_info);
    if (raw_status != 0) return lpr_pacha_status_to_errno(raw_status);
    uint64_t total_kb = system_info.total_usable_memory_bytes / 1024u;
    uint64_t free_kb = system_info.free_memory_bytes / 1024u;
    if (free_kb > total_kb) free_kb = total_kb;
    int64_t status = lpr_proc_write_field_u64(fd, "MemTotal:       ", total_kb, " kB\n", wait_not_ready);
    if (status == 0) status = lpr_proc_write_field_u64(fd, "MemFree:        ", free_kb, " kB\n", wait_not_ready);
    if (status == 0) status = lpr_proc_write_field_u64(fd, "MemAvailable:   ", free_kb, " kB\n", wait_not_ready);
    if (status == 0) status = lpr_proc_write_string(
        fd,
        "Buffers:               0 kB\n"
        "Cached:                0 kB\n"
        "SwapCached:            0 kB\n"
        "Active:                0 kB\n"
        "Inactive:              0 kB\n"
        "Shmem:                 0 kB\n"
        "SwapTotal:             0 kB\n"
        "SwapFree:              0 kB\n", wait_not_ready);
    return status;
}

static int64_t lpr_proc_write_stat_cpu(uint64_t fd, const char *name,
    uint64_t busy_ticks, uint64_t idle_ticks, unsigned *wait_not_ready)
{
    lpr_proc_buffer_t line = {0};
    int64_t status = lpr_proc_buffer_append_string(&line, name);
    /* Native execution service is not partitioned into user/kernel modes.
     * Preserve the measured total in user; other categories are unmeasured.
     * Total CPU usage remains meaningful; a user/system split does not. */
    if (!status) status = lpr_proc_buffer_append_field_u64(&line, " ", busy_ticks, " 0 0 ");
    if (!status) status = lpr_proc_buffer_append_field_u64(&line, "", idle_ticks, " 0 0 0 0 0 0\n");
    return status ? status : lpr_proc_write_all(fd, line.bytes, line.length, wait_not_ready);
}

static int64_t lpr_proc_cpu_ticks(uint64_t cpu, uint64_t *busy, uint64_t *idle)
{
    struct pachaos_timespec execution, monotonic;
    int64_t status = lpr_pacha_clock_gettime(PACHAOS_CLOCK_CPU_EXECUTION_BASE + cpu, &execution);
    if (!status) status = lpr_pacha_clock_gettime(PACHAOS_CLOCK_MONOTONIC, &monotonic);
    if (status) return status;
    if (execution.tv_sec > UINT64_MAX / 100u || monotonic.tv_sec > UINT64_MAX / 100u) return -LPR_LINUX_EOVERFLOW;
    *busy = execution.tv_sec * 100u + execution.tv_nsec / 10000000u;
    const uint64_t elapsed = monotonic.tv_sec * 100u + monotonic.tv_nsec / 10000000u;
    *idle = elapsed > *busy ? elapsed - *busy : 0;
    return 0;
}

static int64_t lpr_proc_write_stat_for_cpus(uint64_t fd, uint64_t count, unsigned *wait_not_ready)
{
    if (!count || count >= (UINT64_C(1) << 32)) return -LPR_LINUX_EIO;
    int64_t status=0;
    uint64_t total_busy = 0, total_idle = 0;
    /* Re-read per-core clocks for lines instead of allocating CPU-count sized
     * scratch space on the small LPR stack. Both samples are cumulative. */
    for (uint64_t cpu=0; cpu<count; ++cpu) {
        uint64_t busy, idle;
        status = lpr_proc_cpu_ticks(cpu, &busy, &idle);
        if (status) return status;
        if (UINT64_MAX-total_busy < busy || UINT64_MAX-total_idle < idle) return -LPR_LINUX_EOVERFLOW;
        total_busy += busy; total_idle += idle;
    }
    status = lpr_proc_write_stat_cpu(fd, "cpu", total_busy, total_idle, wait_not_ready);
    for (uint64_t cpu=0; !status && cpu<count; ++cpu) {
        char name[32] = "cpu";
        const uint64_t n = lpr_proc_format_u64(name+3,cpu);name[3+n]=0;
        uint64_t busy, idle;
        status = lpr_proc_cpu_ticks(cpu, &busy, &idle);
        if (!status) status = lpr_proc_write_stat_cpu(fd, name, busy, idle, wait_not_ready);
    }
    /* Do not invent interrupt/context-switch/runqueue counts. Boot epoch is
     * derived from the existing real and monotonic clock domains. */
    struct pachaos_timespec wall, up;
    if (!status && !lpr_pacha_clock_gettime(PACHAOS_CLOCK_REALTIME,&wall) &&
        !lpr_pacha_clock_gettime(PACHAOS_CLOCK_MONOTONIC,&up) && wall.tv_sec>=up.tv_sec) {
        uint64_t boot=wall.tv_sec-up.tv_sec;
        if(wall.tv_nsec<up.tv_nsec && boot) --boot;
        status=lpr_proc_write_field_u64(fd,"btime ",boot,"\n",wait_not_ready);
    }
    return status;
}

static int64_t lpr_proc_write_stat(uint64_t fd, unsigned *wait_not_ready)
{
    pachaos_system_info_t system_info={0};
    int64_t status=lpr_pacha_syscall1(PACHAOS_SYSCALL_SYSTEM_INFO,(uint64_t)(uintptr_t)&system_info);
    if(status) return lpr_pacha_status_to_errno(status);
    return lpr_proc_write_stat_for_cpus(fd,system_info.online_cpu_count,wait_not_ready);
}

static int64_t lpr_proc_write_hundredths(uint64_t fd, uint64_t ticks, unsigned *wait_not_ready)
{
    int64_t status=lpr_proc_write_u64(fd,ticks/100u,wait_not_ready);
    char decimal[3]={'.',(char)('0'+ticks%100u/10u),(char)('0'+ticks%10u)};
    return status ? status : lpr_proc_write_all(fd,decimal,3,wait_not_ready);
}

static int64_t lpr_proc_write_uptime(uint64_t fd, unsigned *wait_not_ready)
{
    pachaos_system_info_t system={0};
    int64_t status=lpr_pacha_syscall1(PACHAOS_SYSCALL_SYSTEM_INFO,(uint64_t)(uintptr_t)&system);
    if(status) return lpr_pacha_status_to_errno(status);
    struct pachaos_timespec mono;
    status=lpr_pacha_clock_gettime(PACHAOS_CLOCK_MONOTONIC,&mono);
    if(status) return status;
    uint64_t idle_total=0;
    for(uint64_t cpu=0;cpu<system.online_cpu_count;++cpu) {
        uint64_t busy,idle;status=lpr_proc_cpu_ticks(cpu,&busy,&idle);
        if(status) return status;
        if(UINT64_MAX-idle_total<idle) return -LPR_LINUX_EOVERFLOW;
        idle_total+=idle;
    }
    if(mono.tv_sec>UINT64_MAX/100u) return -LPR_LINUX_EOVERFLOW;
    status=lpr_proc_write_hundredths(fd,mono.tv_sec*100u+mono.tv_nsec/10000000u,wait_not_ready);
    if(!status) status=lpr_proc_write_string(fd," ",wait_not_ready);
    if(!status) status=lpr_proc_write_hundredths(fd,idle_total,wait_not_ready);
    if(!status) status=lpr_proc_write_string(fd,"\n",wait_not_ready);
    return status;
}

static int64_t lpr_proc_write_mounts(uint64_t fd, unsigned *wait_not_ready)
{
    lpr_linux_statfs_t root;
    int64_t status=lpr_linux_statfs((uintptr_t)"/",(uintptr_t)&root);
    if (status) return status;
    const char *type="unknown";
    switch (root.f_type) {
    case 0xef53: type="ext4"; break;
    case 0x58465342: type="xfs"; break;
    case 0x9123683e: type="btrfs"; break;
    case 0x01021994: type="tmpfs"; break;
    }
    status=lpr_proc_write_string(fd,"rootfs / ",wait_not_ready);
    if (!status) status=lpr_proc_write_string(fd,type,wait_not_ready);
    if (!status) status=lpr_proc_write_string(fd," rw,relatime 0 0\n",wait_not_ready);
    /* FileD has a fixed per-boot mount layout, not a personality mount API.
     * Query mount identities so RAM roots do not advertise submounts that
     * only exist with the disk root. statfs alone on a directory is not proof
     * that the directory is a separate mount. */
    const char *const paths[]={"/tmp","/run","/dev/shm","/sys","/dev/dri"};
    for (unsigned i=0;!status && i<sizeof(paths)/sizeof(paths[0]);++i) {
        lpr_linux_statfs_t part;
        int64_t query=lpr_linux_statfs((uintptr_t)paths[i],(uintptr_t)&part);
        if (query==-LPR_LINUX_ENOENT) continue;
        if (query) return query;
        if (part.f_type!=0x01021994 ||
            (part.f_fsid[0]==root.f_fsid[0] && part.f_fsid[1]==root.f_fsid[1])) continue;
        status=lpr_proc_write_string(fd,"tmpfs ",wait_not_ready);
        if (!status) status=lpr_proc_write_string(fd,paths[i],wait_not_ready);
        if (!status) status=lpr_proc_write_string(fd," tmpfs rw,nosuid,nodev 0 0\n",wait_not_ready);
    }
    if (!status) status=lpr_proc_write_string(fd,
        "proc /proc proc ro,nosuid,nodev,noexec,relatime 0 0\n"
        "cgroup2 /sys/fs/cgroup cgroup2 rw,nosuid,nodev,noexec,relatime 0 0\n",wait_not_ready);
    return status;
}

typedef struct lpr_proc_root_entry {
    /* Inline names avoid pointer indirection and keep this small table compact.
     * Native LPR pointer relocations are applied by FileD before child mapping. */
    char name[16];
    uint64_t mode;
} lpr_proc_root_entry_t;

/* /proc/<pid> ------------------------------------------------------------
 * The supervisor owns process lifetime, so these files report what it knows:
 * identity, parentage, session, and whether the process has exited without
 * being reaped.  It does not observe scheduling, so a live process is always
 * reported as running. */

typedef enum {
    LPR_PROC_PID_NONE = 0,
    LPR_PROC_PID_DIR,
    LPR_PROC_PID_MAPS,
    LPR_PROC_PID_COMM,
    LPR_PROC_PID_CMDLINE,
    LPR_PROC_PID_ENVIRON,
    LPR_PROC_PID_CGROUP,
    LPR_PROC_PID_STAT,
    LPR_PROC_PID_STATM,
    LPR_PROC_PID_STATUS,
    LPR_PROC_PID_WCHAN,
    LPR_PROC_PID_SYSCALL,
} lpr_proc_pid_kind_t;

/* Splits /proc/<pid>/<leaf> and /proc/self/<leaf>.  Returns 0 for anything
 * else so the caller can fall through to the other /proc handlers, notably
 * /proc/self/fd/<n>, which this must not claim. */
static int lpr_proc_pid_from_path(
    const char *path,
    uint64_t *out_pid,
    const char **out_leaf)
{
    static const char prefix[] = "/proc/";
    const uint64_t prefix_length = (uint64_t)(sizeof(prefix) - 1u);
    for (uint64_t i = 0; i < prefix_length; ++i) {
        if (path[i] != prefix[i]) return 0;
    }

    const char *cursor = path + prefix_length;
    uint64_t pid = 0;
    if (cursor[0] == 's' && cursor[1] == 'e' && cursor[2] == 'l' &&
        cursor[3] == 'f' && (cursor[4] == '\0' || cursor[4] == '/'))
    {
        const int64_t own = lpr_linux_getpid();
        if (own <= 0) return 0;
        pid = (uint64_t)own;
        cursor += 4;
    } else {
        if (*cursor < '0' || *cursor > '9') return 0;
        while (*cursor >= '0' && *cursor <= '9') {
            if (pid > 0x1999999999999999ull) return 0;
            pid = pid * 10u + (uint64_t)(*cursor - '0');
            cursor += 1;
        }
    }
    if (*cursor == '/') {
        cursor += 1;
    } else if (*cursor != '\0') {
        return 0;
    }
    *out_pid = pid;
    *out_leaf = cursor;
    return 1;
}

static lpr_proc_pid_kind_t lpr_proc_pid_kind(const char *leaf)
{
    if (leaf[0] == '\0') return LPR_PROC_PID_DIR;
    if (lpr_strcmp(leaf, "maps") == 0) return LPR_PROC_PID_MAPS;
    if (lpr_strcmp(leaf, "comm") == 0) return LPR_PROC_PID_COMM;
    if (lpr_strcmp(leaf, "cmdline") == 0) return LPR_PROC_PID_CMDLINE;
    if (lpr_strcmp(leaf, "environ") == 0) return LPR_PROC_PID_ENVIRON;
    if (lpr_strcmp(leaf, "cgroup") == 0) return LPR_PROC_PID_CGROUP;
    if (lpr_strcmp(leaf, "stat") == 0) return LPR_PROC_PID_STAT;
    if (lpr_strcmp(leaf, "statm") == 0) return LPR_PROC_PID_STATM;
    if (lpr_strcmp(leaf, "status") == 0) return LPR_PROC_PID_STATUS;
    if (lpr_strcmp(leaf, "wchan") == 0) return LPR_PROC_PID_WCHAN;
    if (lpr_strcmp(leaf, "syscall") == 0) return LPR_PROC_PID_SYSCALL;
    return LPR_PROC_PID_NONE;
}

static int lpr_proc_fd_directory(const char *path, uint64_t *out_pid)
{
    const char *leaf = 0;
    return path && lpr_proc_pid_from_path(path, out_pid, &leaf) &&
        !lpr_strcmp(leaf, "fd") && *out_pid == (uint64_t)lpr_linux_getpid();
}

int lpr_linux_proc_fd_path(const char *path, uint64_t *out_fd, const char **out_tail)
{
    uint64_t pid = 0;
    const char *leaf = 0;
    if (!path || !lpr_proc_pid_from_path(path, &pid, &leaf) ||
        lpr_strncmp(leaf, "fd/", 3u) || pid != (uint64_t)lpr_linux_getpid())
        return 0;
    const char *cursor = leaf + 3;
    if (*cursor < '0' || *cursor > '9') return 0;
    uint64_t fd = 0;
    for (; *cursor >= '0' && *cursor <= '9'; ++cursor) {
        const uint64_t digit = (uint64_t)(*cursor - '0');
        if (fd > (LPR_LINUX_FD_MAX - digit) / 10u) return 0;
        fd = fd * 10u + digit;
    }
    if (*cursor && *cursor != '/') return 0;
    const int has_tail = *cursor == '/';
    while (*cursor == '/') ++cursor;
    *out_fd = fd;
    *out_tail = has_tail && !*cursor ? "." : cursor;
    return 1;
}

int lpr_linux_proc_pid_directory(const char *path, uint64_t *out_pid,
    int64_t *out_status)
{
    uint64_t pid = 0;
    const char *leaf = 0;
    if (!path || !lpr_proc_pid_from_path(path, &pid, &leaf) || *leaf)
        return 0;
    lprs_process_query_t info;
    lpr_memset(&info, 0, sizeof(info));
    const int status = lpr_supervisor_query_process(pid, &info);
    *out_pid = pid;
    *out_status = status == -LPR_LINUX_ESRCH ? -LPR_LINUX_ENOENT : status;
    return 1;
}

int lpr_linux_proc_root_path(const char *path, int64_t *out_status)
{
    uint64_t pid = 0;
    const char *leaf = 0;
    if (!path || !lpr_proc_pid_from_path(path, &pid, &leaf) ||
        lpr_strcmp(leaf, "root")) return 0;
    lprs_process_query_t info;
    lpr_memset(&info, 0, sizeof(info));
    int status = lpr_supervisor_query_process(pid, &info);
    if (!status && info.run_state == LPRS_PROCESS_RUN_STATE_ZOMBIE)
        status = -LPR_LINUX_ESRCH;
    if (!status && pid != (uint64_t)lpr_linux_getpid()) {
        /* proc root and environ require the same read-credentials check.
         * A zero-length probe uses the supervisor's authoritative identity
         * checks without retrieving any environment contents. */
        uint64_t generation = 0, length = 0;
        status = lpr_supervisor_read_environ(pid, 0, &generation, 0, 0, &length);
    }
    *out_status = status == -LPR_LINUX_ESRCH ? -LPR_LINUX_ENOENT : status;
    return 1;
}

int lpr_linux_proc_readlink(
    const char *path, char *target, uint64_t capacity, int64_t *out_status)
{
    if (path && lpr_strcmp(path, "/proc/self") == 0) {
        const int64_t pid = lpr_linux_getpid();
        if (pid <= 0) {
            *out_status = -LPR_LINUX_ENOENT;
            return 1;
        }
        char name[24];
        uint64_t length = lpr_proc_format_u64(name, (uint64_t)pid);
        if (length > capacity) length = capacity;
        lpr_memcpy(target, name, length);
        *out_status = (int64_t)length;
        return 1;
    }
    if (lpr_linux_proc_root_path(path, out_status)) {
        if (!*out_status) {
            if (capacity) target[0] = '/';
            *out_status = capacity ? 1 : 0;
        }
        return 1;
    }
    uint64_t pid = 0;
    const char *leaf = 0;
    if (path == 0 || !lpr_proc_pid_from_path(path, &pid, &leaf) ||
        lpr_strcmp(leaf, "exe") != 0)
        return 0;

    lprs_process_query_t info;
    lpr_memset(&info, 0, sizeof(info));
    const int status = lpr_supervisor_query_process(pid, &info);
    if (status != 0) {
        *out_status = status == -LPR_LINUX_ESRCH ? -LPR_LINUX_ENOENT : status;
        return 1;
    }
    if (info.run_state == LPRS_PROCESS_RUN_STATE_ZOMBIE ||
        info.cmdline[0] != '/') {
        *out_status = -LPR_LINUX_ENOENT;
        return 1;
    }
    uint64_t length = lpr_strnlen(info.cmdline, sizeof(info.cmdline));
    if (length == sizeof(info.cmdline)) {
        *out_status = -LPR_LINUX_ENAMETOOLONG;
        return 1;
    }
    if (length > capacity) length = capacity;
    lpr_memcpy(target, info.cmdline, length);
    *out_status = (int64_t)length;
    return 1;
}

/* R for a process running its own code, S for one sitting inside a call, Z
 * once it has exited without being reaped.  Without a diagnostic sample the
 * only honest answer is R, since the supervisor cannot see scheduling. */
static char lpr_proc_pid_state_char(const lprs_process_query_t *info)
{
    if (info->run_state == LPRS_PROCESS_RUN_STATE_ZOMBIE) return 'Z';
    if (info->diag_valid != 0 && info->syscall_nr != LPRS_DIAG_SYSCALL_NONE)
        return 'S';
    return 'R';
}

static const char *lpr_proc_pid_state_text(char state)
{
    if (state == 'Z') return "Z (zombie)";
    if (state == 'S') return "S (sleeping)";
    return "R (running)";
}

/* Linux names a kernel function here.  There is no kernel function to name, so
 * report the call the process is inside, which is what the field is read for. */
static int64_t lpr_proc_write_pid_wchan(
    uint64_t fd,
    const lprs_process_query_t *info, unsigned *wait_not_ready __attribute__((unused)))
{
    if (info->diag_valid == 0) return lpr_proc_write_string(fd, "0", wait_not_ready);
    if (info->syscall_nr == LPRS_DIAG_SYSCALL_NONE)
        return lpr_proc_write_string(fd, "0", wait_not_ready);
    int64_t status = lpr_proc_write_string(fd, "syscall_", wait_not_ready);
    if (status == 0) status = lpr_proc_write_u64(fd, info->syscall_nr, wait_not_ready);
    return status;
}

/* Linux prints "nr arg0 ... arg5 sp pc", or "running" outside a call. */
static int64_t lpr_proc_write_pid_syscall(
    uint64_t fd,
    const lprs_process_query_t *info, unsigned *wait_not_ready __attribute__((unused)))
{
    if (info->diag_valid == 0 || info->syscall_nr == LPRS_DIAG_SYSCALL_NONE) {
        return lpr_proc_write_string(fd, "running\n", wait_not_ready);
    }
    int64_t status = lpr_proc_write_u64(fd, info->syscall_nr, wait_not_ready);
    if (status == 0)
        status = lpr_proc_write_field_u64(fd, " 0x", info->syscall_arg0, "", wait_not_ready);
    if (status == 0)
        status = lpr_proc_write_field_u64(fd, " 0x", info->syscall_arg1, "", wait_not_ready);
    if (status == 0)
        status = lpr_proc_write_field_u64(
            fd, " enter_tsc=", info->syscall_enter_tick, "", wait_not_ready);
    if (status == 0) status = lpr_proc_write_string(fd, "\n", wait_not_ready);
    return status;
}

/* Linux TASK_COMM_LEN includes the terminating NUL. Keep the supervisor's
 * full diagnostic name internally, but expose the Linux limit in procfs.
 * Consumers such as Konsole bound their stat-name parser by this limit. */
static int64_t lpr_proc_write_task_comm(uint64_t fd,
    const lprs_process_query_t *info, unsigned *wait_not_ready)
{
    const char *name = info->comm[0] ? info->comm : "unknown";
    return lpr_proc_write_all(fd, name, lpr_strnlen(name, 15u), wait_not_ready);
}

static int64_t lpr_proc_write_pid_comm(
    uint64_t fd,
    const lprs_process_query_t *info, unsigned *wait_not_ready __attribute__((unused)))
{
    int64_t status = lpr_proc_write_task_comm(fd, info, wait_not_ready);
    if (status == 0) status = lpr_proc_write_string(fd, "\n", wait_not_ready);
    return status;
}

static int64_t lpr_proc_write_pid_cmdline(
    uint64_t fd,
    const lprs_process_query_t *info, unsigned *wait_not_ready __attribute__((unused)))
{
    /* Linux separates arguments with NUL bytes.  Only the executed path is
     * recorded, so emit that single entry in the same shape. */
    if (info->cmdline[0] == '\0') return 0;
    const uint64_t length = (uint64_t)lpr_strnlen(
        info->cmdline, sizeof(info->cmdline));
    const int64_t status = lpr_proc_write_all(fd, info->cmdline, length, wait_not_ready);
    if (status != 0) return status;
    return lpr_proc_write_all(fd, "", 1u, wait_not_ready);
}

static int64_t lpr_proc_write_pid_status(
    uint64_t fd,
    uint64_t pid,
    const lprs_process_query_t *info, unsigned *wait_not_ready __attribute__((unused)))
{
    const char state = lpr_proc_pid_state_char(info);
    int64_t status = lpr_proc_write_string(fd, "Name:\t", wait_not_ready);
    if (status == 0)
        status = lpr_proc_write_task_comm(fd, info, wait_not_ready);
    if (status == 0) status = lpr_proc_write_string(fd, "\nState:\t", wait_not_ready);
    if (status == 0)
        status = lpr_proc_write_string(fd, lpr_proc_pid_state_text(state), wait_not_ready);
    if (status == 0) status = lpr_proc_write_string(fd, "\n", wait_not_ready);
    if (status == 0) status = lpr_proc_write_field_u64(fd, "Tgid:\t", pid, "\n", wait_not_ready);
    if (status == 0) status = lpr_proc_write_field_u64(fd, "Pid:\t", pid, "\n", wait_not_ready);
    if (status == 0)
        status = lpr_proc_write_field_u64(fd, "PPid:\t", info->ppid, "\n", wait_not_ready);
    if (!status) status = lpr_proc_write_field_u64(fd, "Uid:\t", info->uid, "\t", wait_not_ready);
    if (!status) status = lpr_proc_write_field_u64(fd, "", info->euid, "\t", wait_not_ready);
    if (!status) status = lpr_proc_write_field_u64(fd, "", info->suid, "\t", wait_not_ready);
    if (!status) status = lpr_proc_write_field_u64(fd, "", info->euid, "\n", wait_not_ready);
    if (!status) status = lpr_proc_write_field_u64(fd, "Gid:\t", info->gid, "\t", wait_not_ready);
    if (!status) status = lpr_proc_write_field_u64(fd, "", info->egid, "\t", wait_not_ready);
    if (!status) status = lpr_proc_write_field_u64(fd, "", info->sgid, "\t", wait_not_ready);
    if (!status) status = lpr_proc_write_field_u64(fd, "", info->egid, "\n", wait_not_ready);
    if (status == 0)
        status = lpr_proc_write_field_u64(fd, "NSpid:\t", pid, "\n", wait_not_ready);
    if (!status && (info->resource_valid & PACHAOS_TASK_USAGE_THREADS_VALID))
        status=lpr_proc_write_field_u64(fd,"Threads:\t",info->thread_count,"\n",wait_not_ready);
    if (!status && (info->resource_valid & PACHAOS_TASK_USAGE_MEMORY_VALID)) {
        status=lpr_proc_write_field_u64(fd,"VmSize:\t",info->virtual_bytes/1024," kB\n",wait_not_ready);
        if(!status) status=lpr_proc_write_field_u64(fd,"VmRSS:\t",info->resident_ram_bytes/1024," kB\n",wait_not_ready);
    }
    /* prctl(PR_SET_NO_NEW_PRIVS) is fixed on for every Linux process. */
    if (!status) status = lpr_proc_write_string(fd, "NoNewPrivs:\t1\n", wait_not_ready);
    /* Linux reports the leader thread (TID == PID). Seccomp state lives in
     * the process's own runtime, so only the reader's process can show it. */
    uint32_t seccomp_mode = 0, seccomp_filters = 0;
    if (!status && pid == (uint64_t)lpr_linux_getpid() &&
        lpr_seccomp_status(pid, &seccomp_mode, &seccomp_filters) == 0) {
        status = lpr_proc_write_field_u64(fd, "Seccomp:\t", seccomp_mode, "\n", wait_not_ready);
        if (!status) status = lpr_proc_write_field_u64(
            fd, "Seccomp_filters:\t", seccomp_filters, "\n", wait_not_ready);
    }
    return status;
}

static int64_t lpr_proc_write_pid_stat(
    uint64_t fd,
    uint64_t pid,
    const lprs_process_query_t *info, unsigned *wait_not_ready __attribute__((unused)))
{
    if (!(info->resource_valid & PACHAOS_TASK_USAGE_CPU_VALID)) return -LPR_LINUX_EAGAIN;
    /* Keep Linux's field positions, using native elapsed execution service
     * and RAM-only residency. Unsupported scheduling details retain padding;
     * native execution time has no user/kernel partition. */
    int64_t status = lpr_proc_write_u64(fd, pid, wait_not_ready);
    if (status == 0) status = lpr_proc_write_string(fd, " (", wait_not_ready);
    if (status == 0)
        status = lpr_proc_write_task_comm(fd, info, wait_not_ready);
    if (status == 0) status = lpr_proc_write_string(fd, ") ", wait_not_ready);
    char state[2] = { lpr_proc_pid_state_char(info), '\0' };
    if (status == 0) status = lpr_proc_write_string(fd, state, wait_not_ready);
    if (status == 0) status = lpr_proc_write_field_u64(fd, " ", info->ppid, "", wait_not_ready);
    if (status == 0) status = lpr_proc_write_field_u64(fd, " ", info->pgrp, "", wait_not_ready);
    if (status == 0) status = lpr_proc_write_field_u64(fd, " ", info->sid, "", wait_not_ready);
    uint64_t tty_device=0,tty_pgrp=0,vt_ready=0;
    if (status == 0) status=lpr_tty_session_info(info->sid,&tty_device,&tty_pgrp,&vt_ready);
    if (status == 0) status=lpr_proc_write_field_u64(fd," ",tty_device,"",wait_not_ready);
    if (status == 0) status=tty_device ?
        lpr_proc_write_field_u64(fd," ",tty_pgrp,"",wait_not_ready) :
        lpr_proc_write_string(fd," -1",wait_not_ready);
    if (!status) status=lpr_proc_write_string(fd," 0 0 0 0 0",wait_not_ready); /* 9..13 */
    if (!status) status=lpr_proc_write_field_u64(fd," ",info->execution_ns/10000000u," 0 0 0",wait_not_ready); /* 14..17 */
    if (!status) status=lpr_proc_write_field_u64(fd," 20 0 ",info->thread_count," 0",wait_not_ready); /* 18..21 */
    if (!status) status=lpr_proc_write_field_u64(fd," ",info->started_monotonic_ns/10000000u,"",wait_not_ready);
    if (!status) status=lpr_proc_write_field_u64(fd," ",info->virtual_bytes,"",wait_not_ready);
    if (!status) status=lpr_proc_write_field_u64(fd," ",info->resident_ram_bytes/4096u," 0",wait_not_ready);
    if (!status) status=lpr_proc_write_string(fd,
            " 0 0 0 0 0 0 0"      /* 26-32 startcode..signal blocked */
            " 0 0 0 0 0"          /* 33-37 sigignore sigcatch wchan nswap cnswap */
            " 0 0 0 0 0"          /* 38-42 exit_signal processor rt_priority policy blkio */
            " 0 0 0"              /* 43-45 guest_time cguest_time start_data */
            " 0 0 0 0 0 0"        /* 46-51 end_data..env_end */
            " 0", wait_not_ready);                /* 52    exit_code */
    if (status == 0) status = lpr_proc_write_string(fd, "\n", wait_not_ready);
    return status;
}

static int64_t lpr_proc_write_pid_statm(uint64_t fd, const lprs_process_query_t *info, unsigned *wait_not_ready)
{
    if (!(info->resource_valid & PACHAOS_TASK_USAGE_MEMORY_VALID)) return -LPR_LINUX_EAGAIN;
    int64_t status=lpr_proc_write_u64(fd,info->virtual_bytes/4096u,wait_not_ready);
    if(!status) status=lpr_proc_write_field_u64(fd," ",info->resident_ram_bytes/4096u," 0 0 0 0 0\n",wait_not_ready);
    return status;
}

static int64_t lpr_proc_write_maps(uint64_t fd, unsigned *wait_not_ready)
{
    uint64_t cursor = 0;
    for (;;) {
        pacha_vm_mapping_info_t record;
        const int64_t raw = lpr_pacha_syscall3(PACHA_VM_SYSCALL_QUERY,
            cursor, (uint64_t)(uintptr_t)&record, sizeof(record));
        if (raw == PACHA_SYSCALL_ERR_EMPTY || raw == -PACHA_SYSCALL_ERR_EMPTY)
            return 0;
        if (raw) return lpr_pacha_status_to_errno(raw);
#if LPR_ISOLATION_ENABLED
        lpr_isolation_rwx_view(&record, cursor);
#endif
        char line[80];
        uint64_t next = 0;
        const int64_t length = lpr_proc_maps_line(&record, cursor, line, &next);
        if (length < 0) return length;
        const int64_t status = lpr_proc_write_all(fd, line, (uint64_t)length,
            wait_not_ready);
        if (status) return status;
        cursor = next;
    }
}

static int64_t lpr_proc_write_environ(uint64_t fd, uint64_t pid, unsigned *wait_not_ready)
{
    uint8_t bytes[1024];
    uint64_t offset = 0, generation = 0;
    for (;;) {
        uint64_t length = 0;
        int status = lpr_supervisor_read_environ(pid, offset, &generation,
            bytes, sizeof(bytes), &length);
        if (status) return status == -LPR_LINUX_ESRCH ? -LPR_LINUX_ENOENT : status;
        if (!length) return 0;
        int64_t written = lpr_proc_write_all(fd, bytes, length, wait_not_ready);
        if (written) return written;
        offset += length;
    }
}

static int64_t lpr_proc_pid_snapshot_open(
    const char *path,
    uint64_t pid,
    lpr_proc_pid_kind_t kind,
    uint64_t flags, unsigned *wait_not_ready __attribute__((unused)))
{
    /* This native operation inspects only the current address space. Never
     * return our mappings for another process merely because it exists. */
    if (kind == LPR_PROC_PID_MAPS && pid != (uint64_t)lpr_linux_getpid())
        return -LPR_LINUX_EACCES;
    lprs_process_query_t info;
    lpr_memset(&info, 0, sizeof(info));
    const int needs_resources = kind == LPR_PROC_PID_STAT || kind == LPR_PROC_PID_STATUS || kind == LPR_PROC_PID_STATM;
    const int query_status = needs_resources ? lpr_supervisor_query_process_resources(pid, &info) : lpr_supervisor_query_process(pid, &info);
    if (query_status != 0) return -LPR_LINUX_ENOENT;

    const int64_t staging_fd = lpr_proc_snapshot_create("proc-pid", flags);
    if (staging_fd < 0) return staging_fd;
    int64_t status = 0;
    switch (kind) {
    case LPR_PROC_PID_MAPS:
        status = lpr_proc_write_maps((uint64_t)staging_fd, wait_not_ready);
        break;
    case LPR_PROC_PID_COMM:
        status = lpr_proc_write_pid_comm((uint64_t)staging_fd, &info, wait_not_ready);
        break;
    case LPR_PROC_PID_CMDLINE:
        status = lpr_proc_write_pid_cmdline((uint64_t)staging_fd, &info, wait_not_ready);
        break;
    case LPR_PROC_PID_CGROUP:
        status = lpr_cgroup_proc(pid, (uint64_t)staging_fd, wait_not_ready);
        break;
    case LPR_PROC_PID_ENVIRON:
        status = lpr_proc_write_environ((uint64_t)staging_fd, pid, wait_not_ready);
        break;
    case LPR_PROC_PID_STAT:
        status = lpr_proc_write_pid_stat((uint64_t)staging_fd, pid, &info, wait_not_ready);
        break;
    case LPR_PROC_PID_STATM:
        status = lpr_proc_write_pid_statm((uint64_t)staging_fd, &info, wait_not_ready);
        break;
    case LPR_PROC_PID_STATUS:
        status = lpr_proc_write_pid_status((uint64_t)staging_fd, pid, &info, wait_not_ready);
        break;
    case LPR_PROC_PID_WCHAN:
        status = lpr_proc_write_pid_wchan((uint64_t)staging_fd, &info, wait_not_ready);
        break;
    case LPR_PROC_PID_SYSCALL:
        status = lpr_proc_write_pid_syscall((uint64_t)staging_fd, &info, wait_not_ready);
        break;
    default:
        status = -LPR_LINUX_ENOENT;
        break;
    }
    if (status != 0) {
        (void)lpr_linux_close((uint64_t)staging_fd);
        return status;
    }
    return lpr_proc_snapshot_finish((uint64_t)staging_fd, path, flags);
}

static int lpr_proc_emit_dirent(
    uint8_t *out,
    uint64_t capacity,
    uint64_t *written,
    const char *name,
    uint64_t inode,
    uint64_t mode,
    uint64_t next_offset)
{
    const uint64_t name_length = (uint64_t)lpr_strlen(name);
    const uint16_t record_length = lpr_dirent_reclen(name_length);
    if (*written > capacity || record_length > capacity - *written) return 0;

    uint8_t *record = out + *written;
    lpr_memset(record, 0, record_length);
    *(uint64_t *)(void *)(record + 0u) = inode;
    *(int64_t *)(void *)(record + 8u) = next_offset > 0x7fffffffffffffffull ?
        (int64_t)0x7fffffffffffffffull : (int64_t)next_offset;
    *(uint16_t *)(void *)(record + 16u) = record_length;
    *(uint8_t *)(void *)(record + 18u) = lpr_dtype_from_mode(mode);
    lpr_memcpy(record + 19u, name, (size_t)name_length);
    record[19u + name_length] = '\0';
    *written += record_length;
    return 1;
}

/* Cookies encode the next FD number, not a dense index: concurrent close
 * cannot shift remaining entries or make a close-all loop skip descriptors. */
static int64_t lpr_proc_fd_getdents(uint64_t fd, uint64_t buf, uint64_t count)
{
    if (!buf && count) return -LPR_LINUX_EFAULT;
    if (!count) return 0;
    uint64_t offset = lpr_filed_control_offset(fd), written = 0;
    for (;;) {
        char name[24];
        uint64_t mode = LPR_LINUX_S_IFDIR;
        if (offset < 2) {
            name[0] = '.';
            name[1] = offset ? '.' : 0;
            name[2] = 0;
        } else {
            uint64_t candidate = offset - 2;
            while (candidate < lpr_fd_table_capacity && !lpr_control_fd_active(candidate))
                ++candidate;
            if (candidate >= lpr_fd_table_capacity) break;
            offset = candidate + 2;
            name[lpr_proc_format_u64(name, candidate)] = 0;
            mode = LPR_LINUX_S_IFLNK;
        }
        if (!lpr_proc_emit_dirent((uint8_t *)(uintptr_t)buf, count, &written,
                name, offset + 1, mode, offset + 1)) {
            if (!written) return -LPR_LINUX_EINVAL;
            break;
        }
        ++offset;
    }
    lpr_filed_control_set_offset(fd, offset);
    return (int64_t)written;
}

int64_t lpr_linux_proc_getdents64(uint64_t fd, uint64_t buf, uint64_t count)
{
    static const lpr_proc_root_entry_t fixed_entries[] = {
        { ".", LPR_LINUX_S_IFDIR },
        { "..", LPR_LINUX_S_IFDIR },
        { "self", LPR_LINUX_S_IFLNK },
        { "cpuinfo", LPR_LINUX_S_IFREG },
        { "meminfo", LPR_LINUX_S_IFREG },
        { "stat", LPR_LINUX_S_IFREG },
        { "uptime", LPR_LINUX_S_IFREG },
        { "mounts", LPR_LINUX_S_IFREG },
        { "cgroups", LPR_LINUX_S_IFREG },
        { "version", LPR_LINUX_S_IFREG },
        { "sys", LPR_LINUX_S_IFDIR },
        { "overflowuid", LPR_LINUX_S_IFREG },
        { "overflowgid", LPR_LINUX_S_IFREG },
    };
    enum { LPR_PROC_PID_BATCH = 128u };

    const int64_t binding_status = lpr_filed_fd_binding(fd);
    if (binding_status) return binding_status;
    const lpr_filed_backend_t *file = lpr_filed_backend(fd);
    if (!file) return -LPR_LINUX_ENOENT;
    if (file->reserved1 & LPR_FILED_PROC_FD_DIRECTORY)
        return lpr_proc_fd_getdents(fd, buf, count);
    char current_path[7];
    const int64_t path_bytes = lpr_filed_handle_path(file->handle,
        current_path, sizeof(current_path), 0);
    if (path_bytes != 5 || lpr_memcmp(current_path, "/proc", 5))
        return -LPR_LINUX_ENOENT;
    if (buf == 0 && count != 0) return -LPR_LINUX_EFAULT;
    if (count == 0) return 0;

    uint8_t *out = (uint8_t *)(uintptr_t)buf;
    uint64_t written = 0;
    uint64_t offset = lpr_filed_control_offset(fd);
    const uint64_t fixed_count =
        sizeof(fixed_entries) / sizeof(fixed_entries[0]);

    while (offset < fixed_count) {
        const lpr_proc_root_entry_t *entry = &fixed_entries[offset];
        if (!lpr_proc_emit_dirent(
                out,
                count,
                &written,
                entry->name,
                offset + 1u,
                entry->mode,
                offset + 1u))
        {
            if (written == 0) return -LPR_LINUX_EINVAL;
            lpr_filed_control_set_offset(fd, offset);
            return (int64_t)written;
        }
        offset += 1u;
    }

    uint64_t pids[LPR_PROC_PID_BATCH];
    uint64_t pid_count = 0;
    const int list_status = lpr_supervisor_list_processes(
        offset - fixed_count,
        pids,
        LPR_PROC_PID_BATCH,
        &pid_count);
    if (list_status != 0) {
        lpr_filed_control_set_offset(fd, offset);
        return written != 0 ? (int64_t)written : list_status;
    }

    for (uint64_t i = 0; i < pid_count; ++i) {
        char name[24];
        const uint64_t name_length = lpr_proc_format_u64(name, pids[i]);
        name[name_length] = '\0';
        if (!lpr_proc_emit_dirent(
                out,
                count,
                &written,
                name,
                0x7000000000000000ull + pids[i],
                LPR_LINUX_S_IFDIR,
                offset + 1u))
        {
            if (written == 0) return -LPR_LINUX_EINVAL;
            break;
        }
        offset += 1u;
    }
    lpr_filed_control_set_offset(fd, offset);
    return (int64_t)written;
}

enum lpr_proc_global_kind {
    LPR_PROC_NONE = 0,
    LPR_PROC_CPUINFO,
    LPR_PROC_MEMINFO,
    LPR_PROC_STAT,
    LPR_PROC_UPTIME,
    LPR_PROC_MOUNTS,
    LPR_PROC_VERSION,
    LPR_PROC_TTY_DRIVERS,
    LPR_PROC_CGROUPS,
};

static enum lpr_proc_global_kind lpr_proc_global_kind(const char *path)
{
    if (!path) return LPR_PROC_NONE;
    if (!lpr_strcmp(path, "/proc/cpuinfo")) return LPR_PROC_CPUINFO;
    if (!lpr_strcmp(path, "/proc/meminfo")) return LPR_PROC_MEMINFO;
    if (!lpr_strcmp(path, "/proc/stat")) return LPR_PROC_STAT;
    if (!lpr_strcmp(path, "/proc/uptime")) return LPR_PROC_UPTIME;
    if (!lpr_strcmp(path, "/proc/mounts") || !lpr_strcmp(path, "/proc/self/mounts")) return LPR_PROC_MOUNTS;
    if (!lpr_strcmp(path, "/proc/cgroups")) return LPR_PROC_CGROUPS;
    if (!lpr_strcmp(path, "/proc/version")) return LPR_PROC_VERSION;
    if (!lpr_strcmp(path, "/proc/tty/drivers")) return LPR_PROC_TTY_DRIVERS;
    return LPR_PROC_NONE;
}

int lpr_linux_proc_nonlink(const char *path, int64_t *out_status)
{
    if (lpr_proc_global_kind(path) != LPR_PROC_NONE) {
        *out_status = -LPR_LINUX_EINVAL;
        return 1;
    }
    uint64_t pid = 0;
    const char *leaf = 0;
    if (!path || !lpr_proc_pid_from_path(path, &pid, &leaf))
        return 0;
    if (!lpr_strcmp(leaf, "fd") && pid == (uint64_t)lpr_linux_getpid()) {
        *out_status = -LPR_LINUX_EINVAL;
        return 1;
    }
    if (lpr_proc_pid_kind(leaf) == LPR_PROC_PID_NONE)
        return 0;
    lprs_process_query_t info;
    lpr_memset(&info, 0, sizeof(info));
    const int status = lpr_supervisor_query_process(pid, &info);
    *out_status = status == -LPR_LINUX_ESRCH ? -LPR_LINUX_ENOENT :
        status ? status : -LPR_LINUX_EINVAL;
    return 1;
}

/* Low seven bits select the proc entry; the upper 24 hold its Linux PID.
 * PID zero identifies a global file. The lease bit is independent. */
enum { LPR_PROC_ID_PID_LEAF = 32u, LPR_PROC_ID_FD_DIRECTORY = 63u };

static uint32_t lpr_proc_snapshot_identity(const char *path)
{
    const enum lpr_proc_global_kind global = lpr_proc_global_kind(path);
    if (global != LPR_PROC_NONE) return (uint32_t)global;
    uint64_t pid = 0;
    const char *leaf = 0;
    if (!lpr_proc_pid_from_path(path, &pid, &leaf) || !pid || pid > 0xffffffu)
        return 0;
    const lpr_proc_pid_kind_t kind = lpr_proc_pid_kind(leaf);
    if (kind != LPR_PROC_PID_NONE && kind != LPR_PROC_PID_DIR)
        return (uint32_t)(pid << 8) | (LPR_PROC_ID_PID_LEAF + (uint32_t)kind);
    return 0;
}

int64_t lpr_linux_proc_identity_path(uint32_t identity, char *target, uint64_t capacity)
{
    static const char *const global_paths[] = {
        [LPR_PROC_CPUINFO] = "/proc/cpuinfo",
        [LPR_PROC_MEMINFO] = "/proc/meminfo",
        [LPR_PROC_STAT] = "/proc/stat",
        [LPR_PROC_UPTIME] = "/proc/uptime",
        [LPR_PROC_MOUNTS] = "/proc/mounts",
        [LPR_PROC_VERSION] = "/proc/version",
        [LPR_PROC_TTY_DRIVERS] = "/proc/tty/drivers",
        [LPR_PROC_CGROUPS] = "/proc/cgroups",
    };
    static const char *const leaves[] = {
        [LPR_PROC_PID_MAPS] = "maps", [LPR_PROC_PID_COMM] = "comm",
        [LPR_PROC_PID_CMDLINE] = "cmdline", [LPR_PROC_PID_ENVIRON] = "environ",
        [LPR_PROC_PID_CGROUP] = "cgroup", [LPR_PROC_PID_STAT] = "stat",
        [LPR_PROC_PID_STATM] = "statm", [LPR_PROC_PID_STATUS] = "status",
        [LPR_PROC_PID_WCHAN] = "wchan", [LPR_PROC_PID_SYSCALL] = "syscall",
    };
    const unsigned kind = identity & 0x7fu;
    char path[48];
    const char *name = 0;
    if ((identity >> 8) && kind >= LPR_PROC_ID_PID_LEAF) {
        const unsigned leaf = kind - LPR_PROC_ID_PID_LEAF;
        const char *entry = kind == LPR_PROC_ID_FD_DIRECTORY ? "fd" :
            (leaf < sizeof(leaves) / sizeof(leaves[0]) ? leaves[leaf] : 0);
        if (!entry) return -LPR_LINUX_ENOENT;
        lpr_memcpy(path, "/proc/", 6u);
        const uint64_t length = 6u + lpr_proc_format_u64(path + 6u, identity >> 8);
        path[length] = '/';
        lpr_memcpy(path + length + 1u, entry, lpr_strlen(entry) + 1u);
        name = path;
    } else if (kind < sizeof(global_paths) / sizeof(global_paths[0])) {
        name = global_paths[kind];
    }
    if (!name) return -LPR_LINUX_ENOENT;
    uint64_t length = lpr_strlen(name);
    if (length > capacity) length = capacity;
    lpr_memcpy(target, name, length);
    return (int64_t)length;
}

/* These synthesized files have no inode in the filesystem service. Keep
 * access() consistent with their read-only open() route, without making a
 * snapshot just to check permissions. Unknown paths still use FileD. */
int lpr_linux_proc_snapshot_access(const char *path, uint64_t mode,
    uint64_t flags, int64_t *status)
{
    if (lpr_proc_global_kind(path) == LPR_PROC_NONE) {
        uint64_t pid = 0;
        const char *leaf = 0;
        if (!path || !lpr_proc_pid_from_path(path, &pid, &leaf)) return 0;
        if (!lpr_strcmp(leaf, "environ")) {
            uint64_t generation = 0, length = 0;
            int query = lpr_supervisor_read_environ(pid, 0, &generation, 0, 0, &length);
            if (query) {
                *status = query == -LPR_LINUX_ESRCH ? -LPR_LINUX_ENOENT : query;
                return 1;
            }
        } else if (!lpr_strcmp(leaf, "cgroup")) {
            lprs_process_query_t info;
            int query = lpr_supervisor_query_process(pid, &info);
            if (query) { *status = query == -LPR_LINUX_ESRCH ? -LPR_LINUX_ENOENT : query; return 1; }
        } else if (lpr_strcmp(leaf, "maps")) return 0;
        else if (pid != (uint64_t)lpr_linux_getpid()) {
            *status = -LPR_LINUX_EACCES;
            return 1;
        }
    }
    if ((mode & ~7u) || (flags & ~(0x100u | 0x200u | 0x1000u)))
        *status = -LPR_LINUX_EINVAL;
    else
        *status = (mode & 3u) ? -LPR_LINUX_EACCES : 0;
    return 1;
}

/* A pidfd observes a specific process lifetime, even if its PID is reused. */
static int64_t lpr_proc_pidfd_snapshot(const char *path, const char *number,
    uint64_t flags, unsigned *wait_not_ready)
{
    uint32_t descriptor = 0;
    if (!*number) return -LPR_LINUX_ENOENT;
    for (; *number; ++number) {
        if (*number < '0' || *number > '9') return -LPR_LINUX_ENOENT;
        uint32_t digit = (uint32_t)(*number - '0');
        if (descriptor > (LPR_LINUX_FD_MAX - digit) / 10)
            return -LPR_LINUX_ENOENT;
        descriptor = descriptor * 10 + digit;
    }

    lpr_fd_pin_t pin;
    if (lpr_fd_table_pin(&lpr_control_fd_table, descriptor, &pin))
        return -LPR_LINUX_ENOENT;
    const lpr_event_backend_t *event = pin.state;
    if (pin.ops_id != LPR_FD_OPS_EVENT || !event || event->subtype != LPR_EVENT_BACKEND_PIDFD) {
        lpr_fd_unpin(&pin);
        return -LPR_LINUX_ENOENT;
    }
    const uint64_t pid = event->counter;
    struct pacha_pollfd observer = {.fd = event->wait_fd.raw, .events = PACHA_FD_EVENT_HANGUP};
    int64_t status = lpr_pacha_syscall2(PACHAOS_SYSCALL_FD_POLL, (uintptr_t)&observer, 1);
    lpr_fd_unpin(&pin);
    if (status < 0) return lpr_pacha_status_to_errno(status);
    const int64_t fd = lpr_proc_snapshot_create("proc-pidfd-info", flags);
    if (fd < 0) return fd;
    if (observer.revents) {
        status = lpr_proc_write_string(fd, "Pid:\t-1\nNSpid:\t-1\n", wait_not_ready);
    } else {
        status = lpr_proc_write_field_u64(fd, "Pid:\t", pid, "\n", wait_not_ready);
        if (!status) status = lpr_proc_write_field_u64(fd, "NSpid:\t", pid, "\n", wait_not_ready);
    }
    if (status < 0) {
        (void)lpr_linux_close(fd);
        return status;
    }
    return lpr_proc_snapshot_finish(fd, path, flags);
}

int64_t lpr_linux_proc_snapshot_open(const char *path, uint64_t flags, unsigned *wait_not_ready __attribute__((unused)))
{
    static const char *const names[] = {
        0, "proc-cpuinfo", "proc-meminfo", "proc-stat", "proc-uptime", "proc-mounts", "proc-version", "proc-tty-drivers", "proc-cgroups",
    };
    if (!path) return -LPR_LINUX_EFAULT;
    uint64_t fd_pid = 0;
    if (lpr_proc_fd_directory(path, &fd_pid))
    {
        if ((flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_RDONLY)
            return -LPR_LINUX_EISDIR;
        if (flags & (LPR_LINUX_O_CREAT | LPR_LINUX_O_TRUNC))
            return -LPR_LINUX_EINVAL;
        /* Borrow /proc's directory backing and offset ownership. Identity is
         * carried by the OFD backend, so dup/fork keep the virtual listing. */
        const int64_t fd = lpr_linux_openat_once((uint64_t)-100,
            (uint64_t)(uintptr_t)"/proc", flags | LPR_LINUX_O_DIRECTORY,
            0, 0, wait_not_ready);
        if (fd < 0) return fd;
        lpr_filed_backend_t *file = lpr_filed_backend((uint64_t)fd);
        if (!file) {
            (void)lpr_linux_close((uint64_t)fd);
            return -LPR_LINUX_EIO;
        }
        file->reserved1 |= LPR_FILED_PROC_FD_DIRECTORY;
        if (fd_pid <= 0xffffffu)
            file->reserved2 |= (uint32_t)(fd_pid << 8) | LPR_PROC_ID_FD_DIRECTORY;
        return fd;
    }
    const enum lpr_proc_global_kind kind = lpr_proc_global_kind(path);
    const char *name = names[kind];
    if (kind == LPR_PROC_NONE) {
        uint64_t pid = 0;
        const char *leaf = 0;
        if (!lpr_proc_pid_from_path(path, &pid, &leaf)) return -LPR_LINUX_ENOENT;
        if (lpr_strnlen(leaf, 7) == 7 && !lpr_memcmp(leaf, "fdinfo/", 7) &&
            pid == (uint64_t)lpr_linux_getpid())
            return lpr_proc_pidfd_snapshot(path, leaf + 7, flags, wait_not_ready);
        const lpr_proc_pid_kind_t pid_kind = lpr_proc_pid_kind(leaf);
        /* /proc/self/fd/<n> is served by the next open handler. */
        if (pid_kind == LPR_PROC_PID_NONE || pid_kind == LPR_PROC_PID_DIR)
            return -LPR_LINUX_ENOENT;
        return lpr_proc_pid_snapshot_open(path, pid, pid_kind, flags, wait_not_ready);
    }

    const int64_t staging_fd = lpr_proc_snapshot_create(name, flags);
    if (staging_fd < 0) return staging_fd;
    int64_t status = 0;
    switch (kind) {
    case LPR_PROC_CGROUPS:
        status = lpr_proc_write_string((uint64_t)staging_fd, "#subsys_name\thierarchy\tnum_cgroups\tenabled\n", wait_not_ready);
        break;
    case LPR_PROC_TTY_DRIVERS: {
        uint64_t device=0,pgrp=0,ready=0;
        status=lpr_tty_session_info(0,&device,&pgrp,&ready);
        if(!status && ready) status=lpr_proc_write_string((uint64_t)staging_fd,
            "tty                  /dev/tty       4 1-63 console\n",wait_not_ready);
        break;
    }
    case LPR_PROC_CPUINFO:
        status = lpr_proc_write_cpuinfo((uint64_t)staging_fd, wait_not_ready);
        break;
    case LPR_PROC_MEMINFO:
        status = lpr_proc_write_meminfo((uint64_t)staging_fd, wait_not_ready);
        break;
    case LPR_PROC_STAT:
        status = lpr_proc_write_stat((uint64_t)staging_fd, wait_not_ready);
        break;
    case LPR_PROC_UPTIME:
        status=lpr_proc_write_uptime((uint64_t)staging_fd,wait_not_ready);
        break;
    case LPR_PROC_MOUNTS:
        status = lpr_proc_write_mounts((uint64_t)staging_fd, wait_not_ready);
        break;
    case LPR_PROC_VERSION:
        /* Match the Linux personality's uname identity, not the host kernel. */
        status = lpr_proc_write_string((uint64_t)staging_fd,
            "Linux version 6.12.0 (PachaOS Linux shim)\n", wait_not_ready);
        break;
    default:
        status = -LPR_LINUX_ENOENT;
        break;
    }
    if (status != 0) {
        (void)lpr_linux_close((uint64_t)staging_fd);
        return status;
    }
    return lpr_proc_snapshot_finish((uint64_t)staging_fd, path, flags);
}

/* Resolve relative synthetic proc files from the real FileD directory handle.
 * A bounded local path keeps this off the already large openat stack; longer
 * or non-proc paths continue through normal filesystem resolution. */
static int lpr_proc_relative_path(uint64_t dirfd, const char *path, char resolved[256])
{
    if (!path || !*path || path[0] == '/') return -LPR_LINUX_ENOENT;
    uint64_t handle = 0;
    int64_t status = lpr_dir_handle_for(dirfd, path, &handle);
    if (status || !handle) return -LPR_LINUX_ENOENT;
    status = lpr_filed_handle_path(handle, resolved, 256u-1, 0);
    if (status < 5 || status >= (int64_t)256u-1 ||
        lpr_memcmp(resolved, "/proc", 5) || (status > 5 && resolved[5] != '/'))
        return -LPR_LINUX_ENOENT;
    size_t used = (size_t)status;
    resolved[used] = 0;
    const char *part = path;
    while (*part) {
        while (*part == '/') ++part;
        const char *start = part;
        while (*part && *part != '/') ++part;
        size_t length = (size_t)(part-start);
        if (!length || (length == 1 && *start == '.')) continue;
        if (length == 2 && start[0] == '.' && start[1] == '.') {
            while (used && resolved[used-1] != '/') --used;
            if (used) --used;
            resolved[used] = 0;
            continue;
        }
        if (used+1+length >= 256u) return -LPR_LINUX_ENOENT;
        resolved[used++] = '/';
        lpr_memcpy(resolved+used,start,length); used += length; resolved[used] = 0;
    }
    return 0;
}

__attribute__((noinline)) int64_t lpr_linux_proc_openat(uint64_t dirfd,
    const char *path, uint64_t flags, unsigned *wait_not_ready)
{
    char resolved[256];
    if (lpr_proc_relative_path(dirfd,path,resolved)) return -LPR_LINUX_ENOENT;
    return lpr_linux_proc_snapshot_open(resolved,flags,wait_not_ready);
}
