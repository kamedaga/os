#include "fork-memory.h"
#include <windows.h>

#include "thread.h"
#include "guest-memory.h"
#include "signal.h"
#include "process.h"
#include "vfs.h"
#include "syscall-frame.h"

struct futex_restart {
    uint32_t *address;
    uint32_t value, bitset;
    uint64_t deadline;
    bool timed, realtime, private;
};

enum restart_kind { RESTART_NONE, RESTART_FUTEX, RESTART_POLL };
struct poll_restart {
    void *fds;
    uint32_t count;
    uint64_t deadline;
};

struct win7_thread {
    uintptr_t ip, stack, r9, native_stack;
    uintptr_t fs;
    uint32_t *clear_tid;
    uint32_t *set_tid;
    uintptr_t deferred_stack;
    uint64_t deferred_size;
    char name[16];
    DWORD tid;
    uint32_t linux_tid;
    bool leader;
    struct win7_thread *next;
    struct win7_signal_state signals;
    struct win7_guest_process *process;
    CONTEXT interrupted;
    enum restart_kind restart_kind;
    union {
        struct futex_restart futex;
        struct poll_restart poll;
    } restart;
};

_Static_assert(offsetof(struct win7_thread, native_stack) == 24, "thread entry layout");

extern _Noreturn void win7_enter_interrupt(void);
extern _Noreturn void win7_resume_clone(struct win7_thread *thread);
extern _Noreturn void win7_exit_on_native_stack(struct win7_thread *thread, unsigned status);
extern _Noreturn void win7_resume_vfork(struct win7_thread *thread, struct win7_syscall_frame *frame);

static DWORD fs_key, thread_key = TLS_OUT_OF_INDEXES;
static uint32_t fast_fs_offset;
static struct win7_thread main_thread;
static struct win7_thread *threads = &main_thread;
static SRWLOCK thread_lock = SRWLOCK_INIT;

static uint32_t verified_fs_offset(void)
{
    /* Win7 x64 TEB inline TLS slots. Enable only after testing the actual
       slot against the Win32 TLS API on the running OS. */
    if (fs_key >= 64) return 0;
    typedef LONG (WINAPI *GetVersion)(OSVERSIONINFOW *);
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    GetVersion version = ntdll ? (GetVersion)GetProcAddress(ntdll, "RtlGetVersion") : NULL;
    OSVERSIONINFOW info = {.dwOSVersionInfoSize = sizeof(info)};
    if (!version || version(&info) < 0 || info.dwMajorVersion != 6 || info.dwMinorVersion != 1)
        return 0;

    uint32_t offset = 0x1480 + 8 * fs_key;
    if (!TlsSetValue(fs_key, &main_thread)) return 0;
    uintptr_t value;
    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(value) : "r"((uintptr_t)offset) : "memory");
    bool matches = value == (uintptr_t)&main_thread &&
                   TlsGetValue(fs_key) == &main_thread;
    return TlsSetValue(fs_key, NULL) && matches ? offset : 0;
}

uint32_t win7_fast_fs_offset(void)
{
    return fast_fs_offset;
}

bool win7_threads_init(bool allow_fast_fs)
{
    fs_key = TlsAlloc();
    thread_key = TlsAlloc();
    if (fs_key == TLS_OUT_OF_INDEXES || thread_key == TLS_OUT_OF_INDEXES) return false;
    if (allow_fast_fs) fast_fs_offset = verified_fs_offset();
    main_thread.tid = GetCurrentThreadId();
    main_thread.leader = true;
    main_thread.process = win7_initial_process();
    win7_signal_state_init(&main_thread.signals, NULL);
    return TlsSetValue(thread_key, &main_thread) != 0;
}

uintptr_t win7_get_fs(void)
{
    return (uintptr_t)TlsGetValue(fs_key);
}

int win7_set_fs(uintptr_t base)
{
    return TlsSetValue(fs_key, (void *)base) ? 0 : -12;
}

static struct win7_thread *current_thread(void)
{
    return TlsGetValue(thread_key);
}

struct win7_guest_process *win7_thread_process(void)
{
    if (thread_key == TLS_OUT_OF_INDEXES) return NULL;
    struct win7_thread *thread = current_thread();
    return thread ? thread->process : NULL;
}

uint32_t win7_guest_tid(void)
{
    const struct win7_thread *thread = current_thread();
    return thread->leader ? thread->process->pid : thread->linux_tid;
}

struct win7_signal_state *win7_current_signals(void)
{
    struct win7_thread *thread = current_thread();
    return thread ? &thread->signals : NULL;
}

uintptr_t win7_native_stack(void)
{
    return current_thread()->native_stack;
}

void win7_set_native_stack(uintptr_t stack)
{
    __atomic_store_n(&current_thread()->native_stack, stack, __ATOMIC_RELEASE);
}

static void interrupt_guest(struct win7_thread *thread, uintptr_t native_stack)
{
    HANDLE target = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                                FALSE, thread->tid);
    if (!target) return;
    DWORD suspended = SuspendThread(target);
    if (suspended == 0) {
        CONTEXT saved;
        saved.ContextFlags = CONTEXT_FULL | CONTEXT_SEGMENTS;
        /* While paused, only query thread context and virtual memory.
           An LPR routine may be using the previous saved context. */
        if (GetThreadContext(target, &saved) && win7_guest_code_address(saved.Rip)) {
            thread->interrupted = saved;
            CONTEXT next = saved;
            next.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            next.Rip = (uintptr_t)win7_enter_interrupt;
            next.Rsp = native_stack;
            next.Rcx = (uintptr_t)&thread->interrupted;
            next.EFlags &= ~(0x100u | 0x400u | 0x40000u); /* TF, DF, AC */
            SetThreadContext(target, &next);
        }
    }
    if (suspended != (DWORD)-1) ResumeThread(target);
    CloseHandle(target);
}

static DWORD WINAPI signal_dispatch(void *unused)
{
    (void)unused;
    for (;;) {
        win7_lock_guest_memory();
        AcquireSRWLockShared(&thread_lock);
        for (struct win7_thread *thread = threads; thread; thread = thread->next) {
            uintptr_t stack = __atomic_load_n(&thread->native_stack, __ATOMIC_ACQUIRE);
            if (stack && (win7_process_interrupt_pending(thread->process) ||
                          win7_thread_has_pending_signal(&thread->signals, thread->process)))
                interrupt_guest(thread, stack);
        }
        ReleaseSRWLockShared(&thread_lock);
        win7_unlock_guest_memory();
        Sleep(20);
    }
}

bool win7_start_signal_dispatch(void)
{
    HANDLE thread = CreateThread(NULL, 0, signal_dispatch, NULL, 0, NULL);
    if (!thread) return false;
    CloseHandle(thread);
    return true;
}

static DWORD guest_thread_id(const struct win7_thread *thread)
{
    return thread->leader ? thread->process->pid : thread->linux_tid;
}

int win7_thread_signal(int32_t tid, const lpr_linux_siginfo_t *info)
{
    int result = -3;
    AcquireSRWLockShared(&thread_lock);
    for (struct win7_thread *thread = threads; thread; thread = thread->next) {
        if (thread->process != win7_current_process() || guest_thread_id(thread) != (DWORD)tid) continue;
        result = info->si_signo ? win7_signal_enqueue(&thread->signals, info) : 0;
        break;
    }
    ReleaseSRWLockShared(&thread_lock);
    return result;
}

int64_t win7_getaffinity(int32_t tid, uint64_t size, uint64_t *mask)
{
    if (!mask) return -14;
    WORD groups = GetActiveProcessorGroupCount();
    if (!groups) return -5;
    if (size < groups * sizeof(*mask)) return -22;

    HANDLE target = GetCurrentThread();
    if (tid) {
        target = NULL;
        AcquireSRWLockShared(&thread_lock);
        for (const struct win7_thread *thread = threads; thread; thread = thread->next) {
            if (guest_thread_id(thread) != (DWORD)tid) continue;
            target = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, thread->tid);
            break;
        }
        ReleaseSRWLockShared(&thread_lock);
        if (!target) return -3;
    }
    GROUP_AFFINITY affinity;
    BOOL ok = GetThreadGroupAffinity(target, &affinity);
    if (tid) CloseHandle(target);
    if (!ok || affinity.Group >= groups) return -3;
    for (WORD group = 0; group < groups; ++group)
        mask[group] = group == affinity.Group ? affinity.Mask : 0;
    return groups * sizeof(*mask);
}

static bool unregister_thread(struct win7_thread *thread, bool *last_in_process)
{
    AcquireSRWLockExclusive(&thread_lock);
    struct win7_thread **entry = &threads;
    while (*entry != thread) entry = &(*entry)->next;
    *entry = thread->next;
    struct win7_thread *peer = threads;
    while (peer && peer->process != thread->process) peer = peer->next;
    if (peer && __atomic_load_n(&thread->process->child_count, __ATOMIC_ACQUIRE))
        win7_process_reparent_children(thread->process, guest_thread_id(thread), guest_thread_id(peer));
    if (last_in_process) *last_in_process = !peer;
    bool last = !threads;
    ReleaseSRWLockExclusive(&thread_lock);
    return last;
}

static void register_thread(struct win7_thread *thread)
{
    AcquireSRWLockExclusive(&thread_lock);
    thread->next = threads;
    threads = thread;
    ReleaseSRWLockExclusive(&thread_lock);
}

struct vfork_entry {
    struct win7_thread thread;
    struct win7_syscall_frame *guest_frame;
    struct win7_syscall_frame frame;
    struct win7_syscall_registers registers;
};
_Static_assert(offsetof(struct vfork_entry, thread) == 0, "vfork thread storage");

static DWORD WINAPI vfork_start(void *opaque)
{
    struct vfork_entry *entry = opaque;
    struct win7_thread *thread = &entry->thread;
    if (!TlsSetValue(thread_key, thread) || win7_set_fs(thread->fs) != 0) {
        unregister_thread(thread, NULL);
        win7_process_thread_ended(thread->process);
        VirtualFree(entry, 0, MEM_RELEASE);
        return 127;
    }
    *entry->frame.regs = entry->registers;
    *entry->guest_frame = entry->frame;
    win7_resume_vfork(thread, entry->guest_frame);
}

int win7_thread_start_vfork(struct win7_guest_process *process,
                            const struct win7_syscall_frame *frame, HANDLE *native)
{
    struct vfork_entry *entry = VirtualAlloc(NULL, sizeof(*entry), MEM_RESERVE | MEM_COMMIT,
                                             PAGE_READWRITE);
    if (!entry) return -12;
    struct win7_thread *parent = current_thread(), *thread = &entry->thread;
    thread->process = process;
    thread->leader = true;
    thread->fs = win7_get_fs();
    win7_signal_state_init(&thread->signals, &parent->signals);
    thread->signals.altstack = parent->signals.altstack;
    __builtin_memcpy(thread->name, parent->name, sizeof(thread->name));
    entry->guest_frame = (void *)frame;
    entry->frame = *frame;
    entry->registers = *frame->regs;
    *native = CreateThread(NULL, 0, vfork_start, entry, CREATE_SUSPENDED, &thread->tid);
    if (!*native) {
        VirtualFree(entry, 0, MEM_RELEASE);
        return -11;
    }
    register_thread(thread);
    if (ResumeThread(*native) != (DWORD)-1) return 0;
    unregister_thread(thread, NULL);
    TerminateThread(*native, 127);
    WaitForSingleObject(*native, INFINITE);
    CloseHandle(*native);
    VirtualFree(entry, 0, MEM_RELEASE);
    return -11;
}

int win7_thread_prctl(uint64_t option, char *name)
{
    if (option != 15 && option != 16) return -22; /* PR_SET_NAME, PR_GET_NAME */
    if (!name) return -14;
    struct win7_thread *thread = current_thread();
    if (option == 15) {
        unsigned i = 0;
        for (; i < sizeof(thread->name) - 1 && name[i]; ++i) thread->name[i] = name[i];
        for (; i < sizeof(thread->name); ++i) thread->name[i] = 0;
    } else {
        for (unsigned i = 0; i < sizeof(thread->name); ++i) name[i] = thread->name[i];
    }
    return 0;
}

static DWORD WINAPI thread_start(void *opaque)
{
    struct win7_thread *thread = opaque;
    if (!TlsSetValue(thread_key, thread) || win7_set_fs(thread->fs) != 0)
        ExitProcess(127);
    if (thread->set_tid)
        __atomic_store_n(thread->set_tid, thread->linux_tid, __ATOMIC_RELEASE);
    win7_resume_clone(thread);
}

int64_t win7_clone(uint64_t flags, uintptr_t stack, uint32_t *parent_tid,
                   uint32_t *child_tid, uintptr_t fs, uintptr_t r9, uintptr_t resume_ip)
{
    if (win7_current_process()->record) return -38;
    enum {
        required = 0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x80000,
        parent_settid = 0x100000, child_cleartid = 0x200000, child_settid = 0x1000000,
        allowed = required | 0x40000 | parent_settid | child_cleartid | 0x400000 | child_settid,
    };
    if ((flags & required) != required || (flags & ~(uint64_t)allowed)) return -38;
    if (!stack || !fs || !resume_ip || ((flags & parent_settid) && !parent_tid) ||
        ((flags & (child_settid | child_cleartid)) && !child_tid))
        return -22;

    uint32_t linux_tid = win7_alloc_linux_id();
    if (!linux_tid) return -11;
    struct win7_thread *thread = VirtualAlloc(NULL, sizeof(*thread),
                                             MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!thread) return -12;
    *thread = (struct win7_thread) {
        .ip = resume_ip, .stack = stack, .r9 = r9, .fs = fs,
        .clear_tid = flags & child_cleartid ? child_tid : NULL,
        .set_tid = flags & child_settid ? child_tid : NULL,
        .process = win7_current_process(),
        .linux_tid = linux_tid,
    };
    win7_signal_state_init(&thread->signals, &current_thread()->signals);
    __builtin_memcpy(thread->name, current_thread()->name, sizeof(thread->name));
    DWORD tid;
    HANDLE native = CreateThread(NULL, 0, thread_start, thread, CREATE_SUSPENDED, &tid);
    if (!native) {
        VirtualFree(thread, 0, MEM_RELEASE);
        return -11;
    }
    thread->tid = tid;
    register_thread(thread);

    uint32_t old_tid = 0;
    if (flags & parent_settid) {
        old_tid = __atomic_load_n(parent_tid, __ATOMIC_RELAXED);
        __atomic_store_n(parent_tid, linux_tid, __ATOMIC_RELEASE);
    }
    if (ResumeThread(native) == (DWORD)-1) {
        unregister_thread(thread, NULL);
        if (flags & parent_settid) __atomic_store_n(parent_tid, old_tid, __ATOMIC_RELEASE);
        /* This thread is still suspended and has never run guest code. */
        if (TerminateThread(native, 127)) {
            WaitForSingleObject(native, INFINITE);
            VirtualFree(thread, 0, MEM_RELEASE);
        }
        CloseHandle(native);
        return -11;
    }
    CloseHandle(native);
    return linux_tid;
}

void win7_set_clear_tid(uint32_t *address)
{
    current_thread()->clear_tid = address;
}

bool win7_defer_stack_unmap(uintptr_t address, uint64_t length, uintptr_t active_stack)
{
    struct win7_thread *thread = current_thread();
    if (!thread->native_stack || active_stack < address || active_stack - address >= length)
        return false;
    thread->deferred_stack = address;
    thread->deferred_size = length;
    return true;
}

/* Hold the guest mapping lock while deriving a key and testing the word.
   The broker's namespace mutex orders the comparison, queueing, and wake. */
static struct win7_futex_key futex_key(const uint32_t *word, bool private)
{
    struct win7_futex_key key;
    if (!private && win7_vfs_shared_futex_key((uintptr_t)word, &key)) return key;
    return (struct win7_futex_key){UINT64_MAX - 1, GetCurrentProcessId(), (uintptr_t)word};
}

static void clear_tid(struct win7_thread *thread)
{
    if (!thread->clear_tid) return;
    win7_lock_guest_memory();
    if (win7_guest_memory(thread->clear_tid, sizeof(*thread->clear_tid), true)) {
        __atomic_store_n(thread->clear_tid, 0, __ATOMIC_RELEASE);
        struct win7_futex_key key = futex_key(thread->clear_tid, false);
        win7_process_wake_futex(&key, 1, UINT32_MAX, NULL, 0, NULL, 0);
    }
    win7_unlock_guest_memory();
}

_Noreturn void win7_finish_thread(struct win7_thread *thread, unsigned status)
{
    if (thread->deferred_size) win7_release_guest_stack(thread->deferred_stack, thread->deferred_size);
    clear_tid(thread);
    bool last_in_process;
    bool last = unregister_thread(thread, &last_in_process);
    win7_signal_state_destroy(&thread->signals);
    if (last_in_process) win7_process_thread_ended(thread->process);
    if (last) ExitProcess(status);
    VirtualFree(thread, 0, MEM_RELEASE);
    ExitThread(status);
}

_Noreturn void win7_exit_current(unsigned status)
{
    struct win7_thread *thread = current_thread();
    if (thread != &main_thread) win7_exit_on_native_stack(thread, status);
    clear_tid(thread);
    bool last_in_process;
    bool last = unregister_thread(thread, &last_in_process);
    win7_signal_state_destroy(&thread->signals);
    if (last_in_process) win7_process_thread_ended(thread->process);
    if (last) ExitProcess(status);
    ExitThread(status);
}

static uint64_t realtime_ms(void)
{
    FILETIME time;
    GetSystemTimeAsFileTime(&time);
    uint64_t ticks = ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime;
    return (ticks - UINT64_C(116444736000000000)) / 10000;
}

static int futex_wait(const struct futex_restart *args)
{
    struct win7_futex_wait waiter;
    win7_lock_guest_memory();
    int result = -14;
    if (win7_guest_memory(args->address, sizeof(*args->address), false)) {
        struct win7_futex_key key = futex_key(args->address, args->private);
        result = win7_process_queue_futex(&key, args->address, args->value, args->bitset, &waiter);
    }
    win7_unlock_guest_memory();
    if (result) return result;
    do {
        DWORD wait = INFINITE;
        if (args->timed) {
            uint64_t now = args->realtime ? realtime_ms() : GetTickCount64();
            uint64_t remaining = args->deadline > now ? args->deadline - now : 0;
            DWORD maximum = args->realtime ? 100 : INFINITE - 1;
            wait = remaining < maximum ? (DWORD)remaining : maximum;
        }
        result = win7_process_wait_io(waiter.event, wait);
    } while (result == -110 && (args->realtime ? realtime_ms() : GetTickCount64()) < args->deadline);

    result = win7_process_finish_futex(&waiter, result);
    if (result != -4) return result;
    if (!args->timed) return WIN7_RESTART_SYSCALL;
    struct win7_thread *thread = current_thread();
    thread->restart_kind = RESTART_FUTEX;
    thread->restart.futex = *args;
    return WIN7_RESTART_BLOCK;
}

int64_t win7_restart_syscall(void)
{
    struct win7_thread *thread = current_thread();
    enum restart_kind kind = thread->restart_kind;
    thread->restart_kind = RESTART_NONE;
    if (kind == RESTART_POLL) {
        struct poll_restart restart = thread->restart.poll;
        return win7_vfs_poll_until(restart.fds, restart.count, restart.deadline);
    }
    if (kind != RESTART_FUTEX) return -4;
    struct futex_restart restart = thread->restart.futex;
    return futex_wait(&restart);
}

void win7_save_poll_restart(void *fds, uint32_t count, uint64_t deadline)
{
    struct win7_thread *thread = current_thread();
    thread->restart_kind = RESTART_POLL;
    thread->restart.poll = (struct poll_restart){.fds = fds, .count = count, .deadline = deadline};
}

void win7_cancel_restart(void)
{
    current_thread()->restart_kind = RESTART_NONE;
}

int64_t win7_futex(uint32_t *address, uint64_t operation, uint32_t value,
                   uintptr_t argument, uint32_t *target, uint32_t bitset)
{
    enum { WAIT = 0, WAKE = 1, REQUEUE = 3, CMP_REQUEUE = 4, WAIT_BITSET = 9, WAKE_BITSET = 10, CLOCK_REALTIME = 256 };
    if (!address || ((uintptr_t)address & 3)) return -22;
    unsigned command = operation & 0x7f;
    if (command != WAIT_BITSET && command != WAKE_BITSET && command != CMP_REQUEUE)
        bitset = UINT32_MAX;
    if ((command == WAIT_BITSET || command == WAKE_BITSET) && !bitset) return -22;
    bool private = (operation & 128) != 0; /* FUTEX_PRIVATE_FLAG */
    bool requeue = command == REQUEUE || command == CMP_REQUEUE;
    if (command == WAKE || command == WAKE_BITSET || requeue) {
        if (value > INT32_MAX || (requeue && (!target || ((uintptr_t)target & 3) ||
                                             address == target || argument > INT32_MAX))) return -22;
        win7_lock_guest_memory();
        int result = -14;
        if (win7_guest_memory(address, sizeof(*address), false) &&
            (!requeue || win7_guest_memory(target, sizeof(*target), false))) {
            struct win7_futex_key key = futex_key(address, private), destination;
            if (requeue) destination = futex_key(target, private);
            result = win7_process_wake_futex(&key, value, command == WAKE_BITSET ? bitset : UINT32_MAX,
                                            requeue ? &destination : NULL, requeue ? (uint32_t)argument : 0,
                                            command == CMP_REQUEUE ? address : NULL, bitset);
        }
        win7_unlock_guest_memory();
        return result;
    }
    if (command != WAIT && command != WAIT_BITSET) return -38;
    struct futex_restart wait = {
        .address = address, .value = value, .bitset = bitset, .private = private,
    };
    if (argument) {
        const int64_t *timeout = (const void *)argument;
        if (!win7_guest_memory(timeout, 2 * sizeof(*timeout), false)) return -14;
        int64_t seconds = timeout[0], nanoseconds = timeout[1];
        if (seconds < 0 || nanoseconds < 0 || nanoseconds >= 1000000000) return -22;
        wait.timed = true;
        wait.realtime = command == WAIT_BITSET && (operation & CLOCK_REALTIME);
        uint64_t now = command == WAIT ? GetTickCount64() : 0;
        uint64_t millis = (nanoseconds + 999999) / 1000000;
        if ((uint64_t)seconds > (UINT64_MAX - now - millis) / 1000) wait.deadline = UINT64_MAX;
        else wait.deadline = now + seconds * UINT64_C(1000) + millis;
    }
    return futex_wait(&wait);
}

bool win7_thread_fork_save(struct win7_fork_memory *memory)
{
    const struct win7_thread *thread = current_thread();
    uintptr_t fs = win7_get_fs();
    return win7_fork_memory_write(memory, &fs, sizeof(fs)) &&
           win7_fork_memory_write(memory, thread->name, sizeof(thread->name));
}

bool win7_thread_fork_load(struct win7_fork_memory *memory)
{
    struct win7_thread *thread = current_thread();
    uintptr_t fs;
    return win7_fork_memory_read(memory, &fs, sizeof(fs)) &&
           win7_fork_memory_read(memory, thread->name, sizeof(thread->name)) &&
           win7_set_fs(fs) == 0;
}
