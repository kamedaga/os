#include <windows.h>
#include <shellapi.h>
#include <stdint.h>
#include <stdbool.h>

#include <personality/zpoline.h>
#include <personality/lpr_elf_load.h>
#include <personality/linux_lpr.h>
#include <personality/linux_signal.h>
#include "patch.h"
#include "fork-memory.h"
#include "guest-memory.h"
#include "vfs.h"
#include "thread.h"
#include "syscall-frame.h"
#include "signal.h"
#include "process.h"
#include "elf.h"

typedef LONG (WINAPI *Allocate)(HANDLE, void **, ULONG_PTR, SIZE_T *, ULONG, ULONG);
typedef LONG (WINAPI *Protect)(HANDLE, void **, SIZE_T *, ULONG, ULONG *);

extern void copy_low(const void *bytes, size_t size);
extern void zpoline_entry(void);
extern void win7_signal_restorer(void);
extern _Noreturn void win7_resume_fork(struct win7_syscall_frame *frame);


static unsigned char page[LPR_ZPOLINE_PAGE_SIZE];

static void report(const char *label, uint64_t value)
{
    char line[80];
    unsigned n = 0;
    while (*label) line[n++] = *label++;
    for (int i = 60; i >= 0; i -= 4) line[n++] = "0123456789abcdef"[(value >> i) & 15];
    line[n++] = 13;
    line[n++] = 10;
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, n, &written, NULL);
}

struct elf_header {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct program_header {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

struct section_header {
    uint32_t name, type;
    uint64_t flags, address, offset, size;
    uint32_t link, info;
    uint64_t alignment, entry_size;
};

_Static_assert(sizeof(struct elf_header) == 64, "ELF64 header size");
_Static_assert(sizeof(struct program_header) == 56, "ELF64 program header size");
_Static_assert(sizeof(struct section_header) == 64, "ELF64 section header size");

static uint8_t *image;
static DWORD image_capacity;
static unsigned char random_bytes[16];
static const wchar_t *guest_path;
static const wchar_t *guest_root;
static const wchar_t *guest_cwd;
static const wchar_t *guest_arg0;
static bool guest_root_read_only;
enum { WIN7_MAX_ARGS = 32, WIN7_MAX_ENV = 24, WIN7_ARG_BYTES = 4096 };
static bool profile;
static bool use_veh_only;
static uint64_t profile_start;
static uint64_t fs_faults;
static uint64_t missing_total;
static uint64_t missing_calls[512];
static char arg_bytes[WIN7_ARG_BYTES];
static uintptr_t guest_argv[WIN7_MAX_ARGS];
static unsigned guest_argc;
static uintptr_t guest_env[WIN7_MAX_ENV];
static unsigned guest_envc;

static bool parse_arguments(int argc, wchar_t **argv)
{
    if (!argv || argc < 2) return false;
    int first = 1;
    unsigned used = 0;
    while (first < argc) {
        if (lstrcmpW(argv[first], L"--") == 0) {
            ++first;
            break;
        }
        if (lstrcmpW(argv[first], L"--profile") == 0) {
            profile = true;
            ++first;
        } else if (lstrcmpW(argv[first], L"--tls-veh") == 0) {
            use_veh_only = true;
            ++first;
        } else if (lstrcmpW(argv[first], L"--root") == 0 ||
                   lstrcmpW(argv[first], L"--ro-root") == 0) {
            guest_root_read_only = lstrcmpW(argv[first], L"--ro-root") == 0;
            if (guest_root || ++first == argc) return false;
            guest_root = argv[first++];
        } else if (lstrcmpW(argv[first], L"--cwd") == 0) {
            if (guest_cwd || ++first == argc) return false;
            guest_cwd = argv[first++];
        } else if (lstrcmpW(argv[first], L"--argv0") == 0) {
            if (guest_arg0 || ++first == argc) return false;
            guest_arg0 = argv[first++];
        } else if (lstrcmpW(argv[first], L"--env") == 0) {
            if (++first == argc || guest_envc == WIN7_MAX_ENV || used == sizeof(arg_bytes))
                return false;
            const wchar_t *variable = argv[first++];
            const wchar_t *equals = variable;
            while (*equals && *equals != L'=') ++equals;
            if (equals == variable || !*equals) return false;
            int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, variable, -1,
                                            arg_bytes + used, sizeof(arg_bytes) - used, NULL, NULL);
            if (count <= 0) return false;
            guest_env[guest_envc++] = (uintptr_t)(arg_bytes + used);
            used += count;
        } else {
            break;
        }
    }
    if (first == argc) return false;
    if (argc - first > WIN7_MAX_ARGS) return false;
    guest_path = argv[first];
    guest_argc = argc - first;
    for (unsigned i = 0; i < guest_argc; ++i) {
        if (used == sizeof(arg_bytes)) return false;
        const wchar_t *arg = i == 0 && guest_arg0 ? guest_arg0 : argv[i + first];
        int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, arg, -1,
                                        arg_bytes + used, sizeof(arg_bytes) - used,
                                        NULL, NULL);
        if (count <= 0) return false;
        guest_argv[i] = (uintptr_t)(arg_bytes + used);
        used += count;
    }
    return true;
}


extern _Noreturn void launch_elf(uintptr_t entry, uintptr_t stack);

static LONG CALLBACK emulate_fs_load(EXCEPTION_POINTERS *info)
{
    CONTEXT *ctx = info->ContextRecord;
    struct win7_fs_site record;
    const struct win7_fs_site *site =
        info->ExceptionRecord->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION &&
        win7_find_fs_site(ctx->Rip, &record) ? &record : NULL;
    uintptr_t base = site ? win7_get_fs() : 0;
    if (base) {
        if (profile) __atomic_fetch_add(&fs_faults, 1, __ATOMIC_RELAXED);
        unsigned char *bytes = (void *)(base + site->displacement);
        DWORD64 *const regs[] = {
            &ctx->Rax, &ctx->Rcx, &ctx->Rdx, &ctx->Rbx,
            &ctx->Rsp, &ctx->Rbp, &ctx->Rsi, &ctx->Rdi,
            &ctx->R8, &ctx->R9, &ctx->R10, &ctx->R11,
            &ctx->R12, &ctx->R13, &ctx->R14, &ctx->R15
        };
        DWORD64 *reg = regs[site->reg];
        if (site->operation == 0x89 || site->operation == 0xc7) {
            uint64_t value = site->operation == 0xc7 ? site->immediate : *reg;
            for (unsigned j = 0; j < site->width; ++j)
                bytes[j] = (unsigned char)(value >> (j * 8));
        } else {
            uint64_t value = 0;
            for (unsigned j = 0; j < site->width; ++j)
                value |= (uint64_t)bytes[j] << (j * 8);
            if (site->operation == 0x83) {
                uint64_t flags;
                __asm__ volatile("cmpl %2, %1; pushfq; popq %0"
                                 : "=r"(flags) : "r"((uint32_t)value), "r"(site->immediate) : "cc", "memory");
                ctx->EFlags = (ctx->EFlags & ~0x8d5u) | (flags & 0x8d5u);
            } else {
                if (site->operation == 0x2b) {
                    uint64_t result = *reg, flags;
                    __asm__ volatile("subq %2, %0; pushfq; popq %1"
                                     : "+r"(result), "=r"(flags) : "r"(value) : "cc", "memory");
                    ctx->EFlags = (ctx->EFlags & ~0x8d5u) | (flags & 0x8d5u);
                    value = result;
                }
                *reg = value;
            }
        }
        ctx->Rip += site->length;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    report("guest_exception=", (uint32_t)info->ExceptionRecord->ExceptionCode);
    report("guest_rip=", ctx->Rip);
    return EXCEPTION_CONTINUE_SEARCH;
}

struct anonymous_region {
    uintptr_t base;
    SIZE_T size, reserved;
};
/* Keep Windows mapping changes out of the two-pass fork snapshot. */
static SRWLOCK memory_lock = SRWLOCK_INIT;

void win7_lock_guest_memory(void)
{
    AcquireSRWLockExclusive(&memory_lock);
}

void win7_unlock_guest_memory(void)
{
    ReleaseSRWLockExclusive(&memory_lock);
}
static struct anonymous_region anonymous_regions[512];

static struct anonymous_region *find_anonymous_region(uintptr_t address, uint64_t length)
{
    for (unsigned i = 0; i < sizeof(anonymous_regions) / sizeof(anonymous_regions[0]); ++i) {
        struct anonymous_region *region = &anonymous_regions[i];
        if (region->base && address >= region->base && address - region->base <= region->size &&
            length <= region->size - (address - region->base))
            return region;
    }
    return NULL;
}

static int64_t map_anonymous(uint64_t size, DWORD protection)
{
    if (!size || size > UINT64_MAX - 4095) return -22;
    size = (size + 4095) & ~4095ull;
    for (unsigned i = 0; i < sizeof(anonymous_regions) / sizeof(anonymous_regions[0]); ++i) {
        if (anonymous_regions[i].base) continue;
        void *memory = VirtualAlloc(NULL, size, MEM_TOP_DOWN | MEM_RESERVE | MEM_COMMIT, protection);
        if (!memory) return -12;
        anonymous_regions[i] = (struct anonymous_region){(uintptr_t)memory, size, size};
        return (intptr_t)memory;
    }
    return -12;
}

static int64_t remap_anonymous(uintptr_t address, uint64_t from, uint64_t to,
                                      uint64_t flags)
{
    if ((address & 4095) || !from || !to || from > UINT64_MAX - 4095 ||
        to > UINT64_MAX - 4095 || (flags & ~1ull))
        return -22;
    from = (from + 4095) & ~4095ull;
    to = (to + 4095) & ~4095ull;
    struct anonymous_region *region = find_anonymous_region(address, from);
    if (!region || region->base != address || from != region->size) return -14;
    if (from == to) return address;

    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery((void *)address, &info, sizeof(info)) ||
        info.State != MEM_COMMIT || info.RegionSize < from ||
        (info.Protect != PAGE_READWRITE && info.Protect != PAGE_READONLY && info.Protect != PAGE_NOACCESS))
        return -14;

    if (to < from) {
        if (!VirtualFree((void *)(address + to), from - to, MEM_DECOMMIT)) return -12;
        region->size = to;
        return address;
    }
    if (to <= region->reserved &&
        VirtualAlloc((void *)(address + from), to - from, MEM_COMMIT, info.Protect)) {
        region->size = to;
        return address;
    }

    if (!(flags & 1) || info.Protect == PAGE_NOACCESS) return -12;
    int64_t moved = map_anonymous(to, PAGE_READWRITE);
    if (moved < 0) return moved;
    void *replacement = (void *)(uintptr_t)moved;
    struct anonymous_region *new_region = find_anonymous_region((uintptr_t)moved, to);
    __builtin_memcpy(replacement, (const void *)address, from);
    DWORD old;
    if ((info.Protect != PAGE_READWRITE && !VirtualProtect(replacement, to, info.Protect, &old)) ||
        !VirtualFree((void *)address, 0, MEM_RELEASE)) {
        VirtualFree(replacement, 0, MEM_RELEASE);
        *new_region = (struct anonymous_region){0};
        return -12;
    }
    *region = (struct anonymous_region){0};
    return moved;
}

static int64_t unmap(uintptr_t address, uint64_t size)
{
    if (!size || address % 4096 || size > UINTPTR_MAX - address ||
        size > UINTPTR_MAX - 4095)
        return -22;
    SIZE_T rounded = (size + 4095) & ~(SIZE_T)4095;
    if (rounded > UINTPTR_MAX - address) return -22;
    struct anonymous_region *region = find_anonymous_region(address, rounded);
    if (!region) return -22;
    if (address == region->base && rounded == region->size) {
        if (!VirtualFree((void *)address, 0, MEM_RELEASE)) return -22;
        *region = (struct anonymous_region){0};
        return 0;
    }
    return VirtualFree((void *)address, rounded, MEM_DECOMMIT) ? 0 : -22;
}

void win7_release_guest_stack(uintptr_t address, uint64_t length)
{
    win7_lock_guest_memory();
    (void)unmap(address, length);
    win7_unlock_guest_memory();
}

static uintptr_t heap_base, heap_break;
#define HEAP_CAPACITY (32u * 1024u * 1024u)

static uint64_t set_break(uintptr_t requested)
{
    if (!heap_base) {
        heap_base = (uintptr_t)VirtualAlloc(NULL, HEAP_CAPACITY, MEM_TOP_DOWN | MEM_RESERVE, PAGE_NOACCESS);
        heap_break = heap_base;
    }
    if (!heap_base || requested < heap_base || requested - heap_base > HEAP_CAPACITY)
        return heap_break;
    uintptr_t old_end = (heap_break + 4095) & ~(uintptr_t)4095;
    uintptr_t new_end = (requested + 4095) & ~(uintptr_t)4095;
    if (new_end > old_end && !VirtualAlloc((void *)old_end, new_end - old_end,
                                           MEM_COMMIT, PAGE_READWRITE))
        return heap_break;
    if (new_end < old_end && !VirtualFree((void *)new_end, old_end - new_end, MEM_DECOMMIT))
        return heap_break;
    heap_break = requested;
    return heap_break;
}

static int guest_clock(uint64_t clock, int64_t *out, bool timeval)
{
    if (!out) return -14;
    uint64_t ticks;
    if (clock == 0 || clock == 5) {
        FILETIME time;
        GetSystemTimeAsFileTime(&time);
        ticks = (((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime) -
                UINT64_C(116444736000000000);
    } else if (clock == 1 || clock == 4 || clock == 6 || clock == 7) {
        ticks = GetTickCount64() * 10000;
    } else return -22;
    out[0] = ticks / 10000000;
    out[1] = (ticks % 10000000) * 100 / (timeval ? 1000 : 1);
    return 0;
}

static int64_t guest_uname(char (*out)[65])
{
    if (!out) return -14;
    static const char fields[6][65] = {
        "Linux", "win7-lpr", "6.12.0", "Win7 LPR Linux shim", "x86_64", "localdomain",
    };
    __builtin_memcpy(out, fields, sizeof(fields));
    return 0;
}

typedef BOOLEAN (WINAPI *GuestRandom)(void *, ULONG);
static GuestRandom random_source;

static bool init_random_source(void)
{
    HMODULE entropy = LoadLibraryA("advapi32.dll");
    random_source = entropy ? (GuestRandom)GetProcAddress(entropy, "SystemFunction036") : NULL;
    return random_source != NULL;
}

static int64_t guest_random(void *buffer, uint64_t size, uint64_t flags)
{
    if (flags & ~7ull || (flags & 6) == 6) return -22;
    if (!size) return 0;
    if (!buffer) return -14;
    ULONG available = size > 0x7ffff000u ? 0x7ffff000u : (ULONG)size;
    return random_source(buffer, available) ? (int64_t)available : -5;
}

static int64_t protect_guest_mapping(uint64_t address, uint64_t size, uint64_t protection);

static int64_t guest_membarrier(uint64_t command, uint64_t flags)
{
    static unsigned registered;
    if (flags) return -22;
    switch (command) {
    case LPR_LINUX_MEMBARRIER_CMD_QUERY:
        return LPR_LINUX_MEMBARRIER_PRIVATE_EXPEDITED_MASK;
    case LPR_LINUX_MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
        __atomic_store_n(&registered, 1, __ATOMIC_RELEASE);
        return 0;
    case LPR_LINUX_MEMBARRIER_CMD_PRIVATE_EXPEDITED:
        if (!__atomic_load_n(&registered, __ATOMIC_ACQUIRE)) return -1;
        FlushProcessWriteBuffers();
        return 0;
    default:
        return -22;
    }
}

static int64_t dispatch_linux(uint64_t nr, uint64_t a, uint64_t b, uint64_t c,
                              uint64_t d, uint64_t e, uint64_t f, uintptr_t frame)
{
    switch (nr) {
    case 158: /* arch_prctl(ARCH_SET_FS) */
        if (a != 0x1002 || !b) return -22;
        return win7_set_fs(b);
    case LPR_LINUX_SYS_FORK:
        return win7_process_fork((void *)frame, NULL, profile, use_veh_only);
    case 56: { /* clone */
        enum { CLONE_VM = 0x100, CLONE_VFORK = 0x4000, CLONE_PARENT_SETTID = 0x100000,
               CLONE_CHILD_CLEARTID = 0x200000, CLONE_CHILD_SETTID = 0x1000000 };
        const uint64_t tid_flags = CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID;
        if (!b && a == (CLONE_VM | CLONE_VFORK | LPR_LINUX_SIGCHLD))
            return win7_process_vfork((void *)frame);
        if (!b && (a & ~tid_flags) == LPR_LINUX_SIGCHLD) {
            if ((a & CLONE_PARENT_SETTID) && !c) return -14;
            struct win7_fork_tids tids = {
                .parent_set = a & CLONE_PARENT_SETTID ? (void *)c : NULL,
                .child_set = a & CLONE_CHILD_SETTID ? (void *)d : NULL,
                .child_clear = a & CLONE_CHILD_CLEARTID ? (void *)d : NULL,
            };
            return win7_process_fork((void *)frame, &tids, profile, use_veh_only);
        }
        uintptr_t saved_registers = *(const uintptr_t *)(frame + WIN7_SYSCALL_REGISTER_FRAME);
        uintptr_t resume_ip = *(const uintptr_t *)(saved_registers + WIN7_SYSCALL_RESUME_IP);
        return win7_clone(a, b, (uint32_t *)(uintptr_t)c, (uint32_t *)(uintptr_t)d,
                          e, f, resume_ip);
    }
    case 186: /* gettid */
        return win7_guest_tid();
    case LPR_LINUX_SYS_EXECVE:
        return win7_process_exec((const void *)a, (const void *)b, (const void *)c,
                                 profile, use_veh_only);
    case LPR_LINUX_SYS_VFORK:
        return win7_process_vfork((void *)frame);
    case LPR_LINUX_SYS_WAIT4:
        return win7_process_wait4((int32_t)a, (void *)b, (uint32_t)c, (void *)d, (void *)frame);
    case 218: /* set_tid_address */
        win7_set_clear_tid((uint32_t *)(uintptr_t)a);
        return win7_guest_tid();
    case LPR_LINUX_SYS_MEMBARRIER:
        return guest_membarrier(a, b);
    case 25: /* mremap */
        return remap_anonymous(a, b, c, d);
    case 63: /* uname */
        return guest_uname((void *)(uintptr_t)a);
    case 157: /* prctl */
        return win7_thread_prctl(a, (char *)(uintptr_t)b);
    case 318: /* getrandom */
        return guest_random((void *)(uintptr_t)a, b, c);
    case 12: /* brk */
        return set_break(a);
    case 96: /* gettimeofday */
        if (b) {
            int32_t *zone = (void *)(uintptr_t)b;
            zone[0] = zone[1] = 0;
        }
        return a ? guest_clock(0, (void *)(uintptr_t)a, true) : 0;
    case 229: { /* clock_getres */
        int64_t measured[2];
        if (guest_clock(a, measured, false) != 0) return -22;
        if (!b) return 0;
        DWORD adjustment, increment;
        BOOL disabled;
        if (!GetSystemTimeAdjustment(&adjustment, &increment, &disabled)) return -5;
        int64_t *out = (void *)(uintptr_t)b;
        out[0] = 0;
        out[1] = (int64_t)increment * 100;
        return 0;
    }
    case 228: /* clock_gettime */
        return guest_clock(a, (void *)(uintptr_t)b, false);
    case 9: { /* mmap */
        if (!(d & 0x20)) return win7_vfs_mmap(a, b, c, d, e, f);
        if (!b || c > 3 || e != UINT64_MAX || f != 0) return -22;
        DWORD protection = c & 2 ? PAGE_READWRITE : c & 1 ? PAGE_READONLY : PAGE_NOACCESS;
        if (d == 0x32 && c == 0 && heap_base && a >= heap_base && a <= heap_break &&
            b <= heap_break - a && !(a & 4095)) {
            DWORD old;
            return VirtualProtect((void *)(uintptr_t)a, b, PAGE_NOACCESS, &old)
                ? (int64_t)a : -12;
        }
        if (d == 0x32) return win7_vfs_remap_anonymous(a, b, c);
        if (d == 0x21) return win7_vfs_map_shared_anonymous(b, c);
        if (d != 0x22) return -22;
        return map_anonymous(b, protection);
    }
    case 10: /* mprotect */
        return protect_guest_mapping(a, b, c);
    case 11: { /* munmap */
        int64_t result;
        if (win7_defer_stack_unmap(a, b, (uintptr_t)&result)) return 0;
        return win7_vfs_munmap(a, b, &result) ? result : unmap(a, b);
    }
    case LPR_LINUX_SYS_RT_SIGACTION:
        return win7_rt_sigaction(a, (const void *)b, (void *)c, d);
    case LPR_LINUX_SYS_RT_SIGPROCMASK:
        return win7_rt_sigprocmask(a, (const void *)b, (void *)c, d);
    case LPR_LINUX_SYS_RT_SIGPENDING:
        return win7_rt_sigpending((void *)a, b);
    case LPR_LINUX_SYS_PPOLL:
        return win7_vfs_ppoll((void *)a, b, (void *)c, (const void *)d, e, (void *)frame);
    case LPR_LINUX_SYS_RT_SIGSUSPEND:
        return win7_rt_sigsuspend((const void *)a, b, frame);
    case LPR_LINUX_SYS_RT_SIGRETURN:
        win7_rt_sigreturn(frame);
    case LPR_LINUX_SYS_SIGALTSTACK:
        return win7_sigaltstack((const void *)a, (void *)b, frame);
    case LPR_LINUX_SYS_KILL:
        return win7_kill((int32_t)a, 0, b, false);
    case LPR_LINUX_SYS_TKILL:
        return win7_kill(0, (int32_t)a, b, true);
    case LPR_LINUX_SYS_TGKILL:
        if ((int32_t)a <= 0) return -22;
        return win7_kill((int32_t)a, (int32_t)b, c, true);
    case 95: /* umask */
        return win7_vfs_umask((uint32_t)a);
    case 39: /* getpid */
        return win7_process_pid();
    case LPR_LINUX_SYS_GETPPID:
        return win7_process_ppid();
    case LPR_LINUX_SYS_SETPGID:
        return win7_process_set_group((int32_t)a, (int32_t)b);
    case LPR_LINUX_SYS_GETPGID:
        return win7_process_get_group((int32_t)a, false);
    case LPR_LINUX_SYS_GETPGRP:
        return win7_process_get_group(0, false);
    case LPR_LINUX_SYS_GETSID:
        return win7_process_get_group((int32_t)a, true);
    case LPR_LINUX_SYS_SETSID:
        return win7_process_set_session();
    case 102: case 104: case 107: case 108: /* getuid/getgid/geteuid/getegid */
        return 1000;
    case LPR_LINUX_SYS_RESTART_SYSCALL:
        return win7_restart_syscall();
    case LPR_LINUX_SYS_FUTEX:
        return win7_futex((uint32_t *)(uintptr_t)a, b, c, d, (uint32_t *)(uintptr_t)e, f);
    case 204: /* sched_getaffinity */
        return win7_getaffinity((int32_t)a, b, (void *)(uintptr_t)c);
    case 60:
        if (win7_current_process()->record) win7_process_exit(a & 255, 0);
        win7_exit_current(a & 255);
    case 231:
        if (win7_current_process()->record) win7_process_exit(a & 255, 0);
        if (profile) {
            report("elapsed_ms=", GetTickCount64() - profile_start);
            report("fs_exceptions=", __atomic_load_n(&fs_faults, __ATOMIC_RELAXED));
            for (unsigned i = 0; i < sizeof(missing_calls) / sizeof(missing_calls[0]); ++i) {
                uint64_t count = __atomic_load_n(&missing_calls[i], __ATOMIC_RELAXED);
                if (!count) continue;
                report("missing_syscall=", i);
                report("missing_count=", count);
            }
            report("missing_total=", __atomic_load_n(&missing_total, __ATOMIC_RELAXED));
        }
        win7_process_exit(a & 255, 0);
    default:
        return win7_vfs_syscall(nr, a, b, c, d, e, f);
    }
}

int64_t dispatch(struct win7_syscall_frame *frame, uint64_t nr)
{
    const struct win7_syscall_registers *regs = frame->regs;
    win7_process_checkpoint();
    win7_process_collect_remote_signals();
    bool memory_call = nr == LPR_LINUX_SYS_MMAP || nr == LPR_LINUX_SYS_MPROTECT ||
                       nr == LPR_LINUX_SYS_MUNMAP || nr == LPR_LINUX_SYS_BRK ||
                       nr == LPR_LINUX_SYS_MREMAP || nr == LPR_LINUX_SYS_MSYNC;
    if (memory_call) win7_lock_guest_memory();
    int64_t result = dispatch_linux(nr, regs->rdi, regs->rsi, regs->rdx, regs->r10,
                                    regs->r8, regs->r9, (uintptr_t)frame);
    if (memory_call) win7_unlock_guest_memory();
    win7_process_collect_signals();
    win7_process_checkpoint();
    win7_process_collect_remote_signals();
    frame->restart_nr = UINT64_MAX;
    if (result == WIN7_RESTART_SYSCALL || result == WIN7_RESTART_BLOCK) {
        frame->restart_nr = result == WIN7_RESTART_BLOCK ? LPR_LINUX_SYS_RESTART_SYSCALL : nr;
        frame->signal_stack = win7_native_stack();
        result = -4;
    } else frame->signal_stack = win7_signal_stack();
    if (result == -38) {
        if (profile) __atomic_fetch_add(&missing_total, 1, __ATOMIC_RELAXED);
        if (nr >= sizeof(missing_calls) / sizeof(missing_calls[0]) ||
            __atomic_fetch_add(&missing_calls[nr], 1, __ATOMIC_RELAXED) == 0)
            report("unsupported_syscall=", nr);
    }
    return result;
}

static bool range_ok(uint64_t offset, uint64_t size, uint64_t end)
{
    return offset <= end && size <= end - offset;
}

static bool section_in_executable_segment(const struct program_header *ph, unsigned count,
                                          const struct section_header *section)
{
    for (unsigned i = 0; i < count; ++i) {
        const struct program_header *segment = &ph[i];
        if (segment->type != 1 || !(segment->flags & 1) || section->address < segment->vaddr)
            continue;
        uint64_t offset = section->address - segment->vaddr;
        if (range_ok(offset, section->size, segment->filesz) &&
            section->offset == segment->offset + offset)
            return true;
    }
    return false;
}

static bool patch_elf_code(const struct elf_header *eh, const struct program_header *ph,
                           uint64_t size, uintptr_t bias)
{
    if (!eh->shnum || eh->shentsize != sizeof(struct section_header) ||
        eh->shoff % 8 || !range_ok(eh->shoff, (uint64_t)eh->shnum * eh->shentsize, size))
        return false;
    const struct section_header *sections = (const void *)(image + eh->shoff);
    bool entry_in_code = false;
    for (unsigned i = 0; i < eh->shnum; ++i) {
        const struct section_header *section = &sections[i];
        if (!(section->flags & 4) || !section->size) continue;
        if (section->type != 1 || !(section->flags & 2) ||
            !section_in_executable_segment(ph, eh->phnum, section))
            return false;
        uintptr_t failure_address;
        if (!win7_patch_code((void *)(bias + section->address), section->size, &failure_address)) {
            report("code_patch_failed_at=", failure_address - bias);
            return false;
        }
        if (eh->entry >= section->address && eh->entry - section->address < section->size)
            entry_in_code = true;
    }
    return entry_in_code;
}

static bool read_elf(HANDLE file, DWORD *size)
{
    LARGE_INTEGER zero = {.QuadPart = 0}, saved;
    if (!SetFilePointerEx(file, zero, &saved, FILE_CURRENT)) return false;
    LARGE_INTEGER length;
    if (!GetFileSizeEx(file, &length)) return false;
    if (length.QuadPart < sizeof(struct elf_header) || length.QuadPart > 128u * 1024 * 1024) {
        SetLastError(ERROR_BAD_EXE_FORMAT);
        return false;
    }
    *size = (DWORD)length.QuadPart;
    if (*size > image_capacity) {
        void *buffer = VirtualAlloc(NULL, *size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!buffer) return false;
        if (image) VirtualFree(image, 0, MEM_RELEASE);
        image = buffer;
        image_capacity = *size;
    }
    DWORD got;
    bool ok = SetFilePointerEx(file, zero, NULL, FILE_BEGIN) &&
              ReadFile(file, image, *size, &got, NULL) && got == *size;
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    if (!SetFilePointerEx(file, saved, NULL, FILE_BEGIN)) return false;
    if (!ok) SetLastError(error == ERROR_SUCCESS ? ERROR_READ_FAULT : error);
    return ok;
}

/* A musl-loaded dependency's executable mmap starts at a page-aligned file
   offset. Scan sections by file offset inside that view before enabling RX. */
bool win7_patch_elf_mapping(void *file, void *mapping, uint64_t offset, uint64_t length)
{
    DWORD size;
    if (!read_elf(file, &size)) return false;
    const struct elf_header *eh = (const void *)image;
    const struct lpr_elf_image input = {image, size};
    if (lpr_elf_validate64(&input) != 0 || eh->type != LPR_ELF_TYPE_DYN ||
        eh->phentsize != sizeof(struct program_header) || eh->phoff % 8 ||
        !eh->shnum || eh->shentsize != sizeof(struct section_header) ||
        eh->shoff % 8 || !range_ok(eh->shoff, (uint64_t)eh->shnum * eh->shentsize, size))
        return false;
    const struct program_header *ph = (const void *)(image + eh->phoff);
    const struct section_header *sections = (const void *)(image + eh->shoff);
    bool patched = false;
    for (unsigned i = 0; i < eh->shnum; ++i) {
        const struct section_header *section = &sections[i];
        if (!(section->flags & 4) || !section->size ||
            section->offset >= offset + length || section->offset + section->size <= offset)
            continue;
        if (section->offset < offset || !range_ok(section->offset - offset, section->size, length) ||
            !range_ok(section->offset, section->size, size) || section->type != 1 ||
            !(section->flags & 2) || !section_in_executable_segment(ph, eh->phnum, section))
            return false;
        uintptr_t failure_address;
        if (!win7_patch_code((uint8_t *)mapping + (section->offset - offset),
                             section->size, &failure_address)) {
            report("dso_patch_failed_at=", failure_address - (uintptr_t)mapping + offset);
            return false;
        }
        patched = true;
    }
    return patched && FlushInstructionCache(GetCurrentProcess(), mapping, length);
}

struct loaded_elf {
    uintptr_t allocation, length, bias, entry, phdr;
    uint16_t phent, phnum;
};

static struct loaded_elf main_image, interpreter_image;

struct fork_runtime {
    struct loaded_elf main, interpreter;
    uintptr_t heap_base, heap_break, frame, restorer;
    uint32_t fast_fs;
};

static bool save_fork_memory(struct win7_fork_memory *memory, const struct fork_runtime *runtime)
{
    if (!win7_fork_memory_write(memory, runtime, sizeof(*runtime)) ||
        !win7_fork_memory_write(memory, anonymous_regions, sizeof(anonymous_regions))) return false;
    for (unsigned i = 0; i < sizeof(anonymous_regions) / sizeof(*anonymous_regions); ++i) {
        const struct anonymous_region *region = &anonymous_regions[i];
        if (region->base && !win7_fork_memory_save_region(memory, region->base, region->reserved, true))
            return false;
    }
    return (!main_image.allocation ||
            win7_fork_memory_save_region(memory, main_image.allocation, main_image.length, true)) &&
           (!interpreter_image.allocation ||
            win7_fork_memory_save_region(memory, interpreter_image.allocation, interpreter_image.length, true)) &&
           (!heap_base || win7_fork_memory_save_region(memory, heap_base, HEAP_CAPACITY, true)) &&
           win7_vfs_fork_save(memory) && win7_patch_fork_save(memory) &&
           win7_signal_fork_save(memory) && win7_thread_fork_save(memory);
}

int win7_fork_snapshot(const struct win7_syscall_frame *frame, HANDLE supervisor,
                       struct win7_exec_image *image)
{
    const struct fork_runtime runtime = {
        .main = main_image, .interpreter = interpreter_image,
        .heap_base = heap_base, .heap_break = heap_break,
        .frame = (uintptr_t)frame, .restorer = (uintptr_t)win7_signal_restorer,
        .fast_fs = win7_fast_fs_offset(),
    };
    struct win7_fork_memory memory = {.size = SIZE_MAX};
    if (!save_fork_memory(&memory, &runtime)) return -95;
    size_t size = memory.used;
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                        (DWORD)(size >> 32), (DWORD)size, NULL);
    if (!section) return -12;
    memory = (struct win7_fork_memory){.size = size, .data = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, size)};
    int result = -12;
    if (memory.data) {
        if (!save_fork_memory(&memory, &runtime) || memory.used != size) result = -5;
        else if (DuplicateHandle(GetCurrentProcess(), section, supervisor, &image->fork_section,
                                 FILE_MAP_READ, TRUE, 0)) {
            image->fork_size = size;
            result = 0;
        }
        UnmapViewOfFile(memory.data);
    }
    CloseHandle(section);
    return result;
}

static struct win7_syscall_frame *restore_fork(const struct win7_exec_image *image)
{
    struct win7_fork_memory memory = {
        .size = image->fork_size,
        .data = MapViewOfFile(image->fork_section, FILE_MAP_READ, 0, 0, image->fork_size),
    };
    CloseHandle(image->fork_section);
    if (!memory.data) return NULL;
    struct fork_runtime runtime;
    bool restored = win7_fork_memory_read(&memory, &runtime, sizeof(runtime)) &&
                    runtime.restorer == (uintptr_t)win7_signal_restorer &&
                    runtime.fast_fs == win7_fast_fs_offset() &&
                    win7_fork_memory_read(&memory, anonymous_regions, sizeof(anonymous_regions));
    for (unsigned i = 0; restored && i < sizeof(anonymous_regions) / sizeof(*anonymous_regions); ++i) {
        const struct anonymous_region *region = &anonymous_regions[i];
        if (region->base) restored = win7_fork_memory_load_region(&memory, region->base, region->reserved, true);
    }
    if (restored) {
        main_image = runtime.main;
        interpreter_image = runtime.interpreter;
        heap_base = runtime.heap_base;
        heap_break = runtime.heap_break;
        restored = (!main_image.allocation ||
                    win7_fork_memory_load_region(&memory, main_image.allocation, main_image.length, true)) &&
                   (!interpreter_image.allocation ||
                    win7_fork_memory_load_region(&memory, interpreter_image.allocation, interpreter_image.length, true)) &&
                   (!heap_base || win7_fork_memory_load_region(&memory, heap_base, HEAP_CAPACITY, true)) &&
                   win7_vfs_fork_load(&memory, image) && win7_patch_fork_load(&memory) &&
                   win7_signal_fork_load(&memory) && win7_thread_fork_load(&memory) &&
                   memory.used == memory.size && init_random_source();
    }
    UnmapViewOfFile(memory.data);
    return restored ? (void *)runtime.frame : NULL;
}


static void release_elf(struct loaded_elf *elf)
{
    if (!elf->allocation) return;
    win7_forget_fs_sites(elf->allocation, elf->length);
    VirtualFree((void *)elf->allocation, 0, MEM_RELEASE);
    *elf = (struct loaded_elf){0};
}

static int load_elf(HANDLE file, uintptr_t preferred, struct loaded_elf *loaded,
                     char *interpreter, size_t path_capacity)
{
    DWORD size;
    if (!read_elf(file, &size)) {
        DWORD error = GetLastError();
        if (error == ERROR_BAD_EXE_FORMAT) return -8;
        if (error == ERROR_NOT_ENOUGH_MEMORY || error == ERROR_OUTOFMEMORY ||
            error == ERROR_COMMITMENT_LIMIT) return -12;
        return -5;
    }
    const struct elf_header *eh = (const void *)image;
    const struct lpr_elf_image input = {image, size};
    if (lpr_elf_validate64(&input) != 0 || eh->phentsize != sizeof(struct program_header) ||
        eh->phoff % 8 || (!interpreter && eh->type != LPR_ELF_TYPE_DYN))
        return -8;
    const struct program_header *ph = (const void *)(image + eh->phoff);
    uint64_t low = UINT64_MAX, high = 0, phdr = 0;
    for (unsigned i = 0; i < eh->phnum; ++i) {
        const struct program_header *segment = &ph[i];
        if (segment->type == 3) {
            if (!interpreter || *interpreter || segment->filesz < 2 ||
                segment->filesz > path_capacity ||
                !range_ok(segment->offset, segment->filesz, size) ||
                image[segment->offset + segment->filesz - 1] != 0)
                return -8;
            if (!image[segment->offset]) return -2;
            for (uint64_t j = 0; j < segment->filesz; ++j)
                interpreter[j] = image[segment->offset + j];
        }
        if (segment->type == 6) phdr = segment->vaddr;
        if (segment->type != LPR_ELF_PT_LOAD) continue;
        uint64_t begin, end;
        if (lpr_elf_load_range(segment->offset, segment->vaddr, segment->filesz,
                               segment->memsz, size, &begin, &end) != 0 || end > UINT32_MAX)
            return -8;
        if (begin == end) continue;
        if (begin < low) low = begin;
        if (end > high) high = end;
    }
    if (!phdr) {
        uint64_t bytes = eh->phnum * sizeof(*ph);
        for (unsigned i = 0; i < eh->phnum; ++i) {
            if (ph[i].type == 1 && eh->phoff >= ph[i].offset &&
                range_ok(eh->phoff - ph[i].offset, bytes, ph[i].filesz)) {
                phdr = ph[i].vaddr + eh->phoff - ph[i].offset;
                break;
            }
        }
    }
    if ((interpreter && !phdr) || low == UINT64_MAX) return -8;
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    if (system.dwPageSize != LPR_ZPOLINE_PAGE_SIZE) return -8;
    low &= ~(uint64_t)(system.dwAllocationGranularity - 1);
    if (high - low > 0x1000000 || (eh->type == LPR_ELF_TYPE_EXEC && low < LPR_LOW_USER_MIN_VA))
        return -8;

    uintptr_t requested = eh->type == LPR_ELF_TYPE_EXEC ? low : preferred + low;
    uintptr_t mapped = (uintptr_t)VirtualAlloc((void *)requested, high - low,
                                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mapped && eh->type == LPR_ELF_TYPE_DYN)
        mapped = (uintptr_t)VirtualAlloc(NULL, high - low, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mapped || mapped < low) {
        report("elf_reservation_win32_error=", GetLastError());
        report("elf_reservation_base=", requested);
        if (mapped) VirtualFree((void *)mapped, 0, MEM_RELEASE);
        return -12;
    }
    uintptr_t bias = mapped - low;
    struct loaded_elf candidate = {mapped, high - low, bias, bias + eh->entry,
                                   bias + phdr, eh->phentsize, eh->phnum};
    for (unsigned i = 0; i < eh->phnum; ++i) {
        const struct program_header *segment = &ph[i];
        if (segment->type != 1 || !segment->memsz) continue;
        unsigned char *destination = (void *)(bias + segment->vaddr);
        for (uint64_t j = 0; j < segment->filesz; ++j)
            destination[j] = image[segment->offset + j];
    }
    if (!patch_elf_code(eh, ph, size, bias)) goto failed;
    DWORD old;
    if (!VirtualProtect((void *)mapped, high - low, PAGE_NOACCESS, &old)) goto failed;
    for (unsigned i = 0; i < eh->phnum; ++i) {
        const struct program_header *segment = &ph[i];
        if (segment->type != 1 || !segment->memsz) continue;
        DWORD protection = segment->flags & 1 ? PAGE_EXECUTE_READ :
                           segment->flags & 2 ? PAGE_READWRITE : PAGE_READONLY;
        if (!VirtualProtect((void *)(bias + segment->vaddr), segment->memsz, protection, &old))
            goto failed;
    }
    if (!FlushInstructionCache(GetCurrentProcess(), (void *)mapped, high - low)) goto failed;
    *loaded = candidate;
    return 0;
failed:
    release_elf(&candidate);
    return -8;
}

static bool image_contains(const struct loaded_elf *elf, uintptr_t address, uint64_t size)
{
    return elf->allocation && address >= elf->allocation &&
           range_ok(address - elf->allocation, size, elf->length);
}

/* Called with the mapping lock held. TLS thunks and the Windows transition
   code lie outside these executable guest allocations. */
bool win7_guest_code_address(uintptr_t address)
{
    if (!image_contains(&main_image, address, 1) &&
        !image_contains(&interpreter_image, address, 1) &&
        !win7_vfs_mapping_contains(address, 1, true)) return false;
    MEMORY_BASIC_INFORMATION region;
    return VirtualQuery((void *)address, &region, sizeof(region)) &&
           region.State == MEM_COMMIT &&
           (region.Protect == PAGE_EXECUTE_READ || region.Protect == PAGE_EXECUTE);
}

static int64_t protect_guest_mapping(uint64_t address, uint64_t size, uint64_t protection)
{
    if ((address & 4095) || (protection & ~7ull) || size > UINT64_MAX - 4095)
        return -22;
    if (!size) return 0;
    size = (size + 4095) & ~4095ull;
    /* ld-musl uses mprotect for RELRO, after relocations. Executable
       permissions are installed by the loader on validated ELF sections. */
    DWORD desired = protection & 2 ? PAGE_READWRITE :
                    protection & 1 ? PAGE_READONLY : PAGE_NOACCESS;
    DWORD old;
    if (!find_anonymous_region(address, size) &&
        !image_contains(&main_image, address, size) &&
        !image_contains(&interpreter_image, address, size) &&
        !win7_vfs_mapping_contains(address, size, false))
        return -12;
    if (protection & 4) return -13;
    return VirtualProtect((void *)(uintptr_t)address, size, desired, &old) ? 0 : -13;
}

static int load_guest(uintptr_t *entry, HANDLE executable)
{
    HANDLE file = executable ? executable :
        CreateFileW(guest_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? -2 :
               error == ERROR_ACCESS_DENIED ? -13 : -5;
    }
    char interpreter[MAX_PATH] = {0};
    int result = load_elf(file, LPR_IMAGE_MAIN_DYN_BASE_VA, &main_image,
                          interpreter, sizeof(interpreter));
    CloseHandle(file);
    if (result) return result;
    if (*interpreter) {
        result = win7_vfs_open_image(interpreter, &file);
        if (result) goto failed;
        result = load_elf(file, LPR_IMAGE_INTERP_DYN_BASE_VA, &interpreter_image, NULL, 0);
        CloseHandle(file);
        if (result) {
            if (result == -8) result = -80; /* ELIBBAD */
            goto failed;
        }
    }

    if (!init_random_source() || guest_random(random_bytes, sizeof(random_bytes), 0) < 0) {
        result = -5;
        goto failed;
    }

    *entry = *interpreter ? interpreter_image.entry : main_image.entry;
    return 0;
failed:
    release_elf(&interpreter_image);
    release_elf(&main_image);
    return result;
}

static uintptr_t make_initial_stack(uintptr_t top, const struct win7_exec_image *image)
{
    unsigned argc = image ? image->argc : guest_argc;
    unsigned envc = image ? image->envc : guest_envc;
    uintptr_t execfn;
    uintptr_t args[WIN7_MAX_ARGS], env[WIN7_MAX_ENV];
    char *strings = NULL;
    if (image) {
        unsigned path_bytes = 0;
        while (image->execfn[path_bytes]) ++path_bytes;
        ++path_bytes;
        top -= image->used + path_bytes;
        strings = (void *)top;
        __builtin_memcpy(strings, image->strings, image->used);
        execfn = top + image->used;
        __builtin_memcpy((void *)execfn, image->execfn, path_bytes);
    } else {
        for (unsigned vector = 0; vector < 2; ++vector) {
            unsigned count = vector ? envc : argc;
            const uintptr_t *input = vector ? guest_env : guest_argv;
            uintptr_t *output = vector ? env : args;
            for (unsigned i = 0; i < count; ++i) {
                const char *arg = (const void *)input[i];
                size_t bytes = 1;
                while (arg[bytes - 1]) ++bytes;
                top -= bytes;
                __builtin_memcpy((void *)top, arg, bytes);
                output[i] = top;
            }
        }
        execfn = args[0];
    }
    top -= sizeof(random_bytes);
    __builtin_memcpy((void *)top, random_bytes, sizeof(random_bytes));
    const uint64_t auxv[] = {
        LPR_IMAGE_AT_PHDR, main_image.phdr, LPR_IMAGE_AT_PHENT, main_image.phent,
        LPR_IMAGE_AT_PHNUM, main_image.phnum, LPR_IMAGE_AT_PAGESZ, LPR_ZPOLINE_PAGE_SIZE,
        LPR_IMAGE_AT_BASE, interpreter_image.bias, LPR_IMAGE_AT_ENTRY, main_image.entry,
        LPR_IMAGE_AT_UID, 1000, LPR_IMAGE_AT_EUID, 1000,
        LPR_IMAGE_AT_GID, 1000, LPR_IMAGE_AT_EGID, 1000,
        LPR_IMAGE_AT_SECURE, 0, LPR_IMAGE_AT_RANDOM, top,
        LPR_IMAGE_AT_EXECFN, execfn, LPR_IMAGE_AT_NULL, 0
    };
    unsigned slots = argc + envc + 3 + sizeof(auxv) / sizeof(auxv[0]);
    uintptr_t initial = (top - slots * sizeof(uint64_t)) & ~(uintptr_t)15;
    uint64_t *initial_stack = (void *)initial;
    unsigned sp = 0;
    initial_stack[sp++] = argc;
    for (unsigned vector = 0; vector < 2; ++vector) {
        unsigned count = vector ? envc : argc;
        const uintptr_t *direct = vector ? env : args;
        for (unsigned i = 0; i < count; ++i) {
            if (image) {
                initial_stack[sp++] = (uintptr_t)strings;
                while (*strings++) {}
            } else initial_stack[sp++] = direct[i];
        }
        initial_stack[sp++] = 0;
    }
    for (unsigned i = 0; i < sizeof(auxv) / sizeof(auxv[0]); ++i)
        initial_stack[sp++] = auxv[i];
    return initial;
}

static int run(int argc, wchar_t **argv)
{
    const struct win7_exec_image *image = win7_process_replacement();
    if (image) {
        guest_path = image->host;
        guest_root = image->root;
        guest_cwd = image->cwd;
        guest_root_read_only = image->read_only;
        profile = image->profile;
        use_veh_only = image->veh_only;
    } else if (!parse_arguments(argc, argv)) {
        static const char usage[] = "Usage: lpr.exe [--profile] [--tls-veh] [--root DIRECTORY] [--env NAME=VALUE] [--] guest.elf [args...]\r\n";
        DWORD wrote;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), usage, sizeof(usage) - 1, &wrote, NULL);
        return 10;
    }
    profile_start = GetTickCount64();
    if (!win7_signals_init() || !win7_threads_init(!use_veh_only)) return 7;
    if (!win7_vfs_init(guest_path, guest_root, guest_root_read_only, guest_cwd, image)) return 11;
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    Allocate allocate = (Allocate)GetProcAddress(ntdll, "NtAllocateVirtualMemory");
    Protect protect = (Protect)GetProcAddress(ntdll, "NtProtectVirtualMemory");
    if (!allocate || !protect) return 1;

    void *base = (void *)1;
    SIZE_T size = LPR_ZPOLINE_PAGE_SIZE;
    LONG status = allocate(GetCurrentProcess(), &base, 0, &size,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (status < 0 || base != NULL || size < LPR_ZPOLINE_PAGE_SIZE) return 2;

    if (lpr_build_zpoline_page(page, (uintptr_t)zpoline_entry) != 0) return 3;
    copy_low(page, sizeof(page));
    size = sizeof(page);
    ULONG previous;
    status = protect(GetCurrentProcess(), &base, &size, PAGE_EXECUTE_READ, &previous);
    if (status < 0) return 4;
    if (!FlushInstructionCache(GetCurrentProcess(), base, size)) return 5;

    if (!AddVectoredExceptionHandler(1, emulate_fs_load)) return 8;
    uintptr_t native_stack;
    __asm__ volatile("mov %%rsp, %0" : "=r"(native_stack));
    win7_set_native_stack(native_stack);
    if (image && image->fork_section) {
        struct win7_syscall_frame *frame = restore_fork(image);
        if (!frame) {
            win7_process_startup_error(-12);
            return 9;
        }
        if (!win7_start_signal_dispatch()) return 7;
        uint32_t *set_tid = (void *)image->fork_set_tid;
        if (set_tid && win7_guest_memory(set_tid, sizeof(*set_tid), true))
            __atomic_store_n(set_tid, win7_guest_tid(), __ATOMIC_RELEASE);
        win7_set_clear_tid((void *)image->fork_clear_tid);
        win7_process_ready();
        win7_resume_fork(frame);
    }
    if (image && win7_signals_import_exec(image)) return 7;
    uintptr_t entry;
    int load = load_guest(&entry, image ? image->executable : NULL);
    if (load) {
        if (image) win7_process_startup_error(load);
        report("elf_load_errno=", (uint64_t)-load);
        return 6;
    }
    /* The guest stack is guest memory, independent of the Windows thread's
       startup stack and its loader frames. */
    enum { GUEST_STACK_BYTES = 8 * 1024 * 1024, GUEST_STACK_GUARD = 4096 };
    int64_t stack = map_anonymous(GUEST_STACK_BYTES, PAGE_READWRITE);
    if (stack < 0) return 9;
    DWORD old;
    if (!VirtualProtect((void *)(uintptr_t)stack, GUEST_STACK_GUARD, PAGE_NOACCESS, &old))
        return 9;
    uintptr_t initial = make_initial_stack((uintptr_t)stack + GUEST_STACK_BYTES, image);
    if (image) {
        int status = win7_process_import_children(image);
        if (status) win7_process_startup_error(status);
    }
    if (!win7_start_signal_dispatch()) return 7;
    win7_process_ready();
    launch_elf(entry, initial);
}

void entry(void)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) ExitProcess(125);
    uint32_t exit_code;
    if (!win7_process_bootstrap(&argc, &argv, &exit_code)) ExitProcess(exit_code);
    int result = run(argc, argv);
    win7_process_startup_error(result == 9 ? -12 : -5);
    report("host_exit=", result);
    ExitProcess(result);
}
