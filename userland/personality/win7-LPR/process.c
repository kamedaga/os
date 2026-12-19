#include <windows.h>

#include "process.h"
#include "console.h"
#include "guest-memory.h"
#include "file-metadata.h"
#include "signal.h"
#include "thread.h"
#include "vfs.h"
#include "syscall-frame.h"

static struct win7_guest_process initial_process;
static const wchar_t worker_option[] = L"--lpr-worker";
static const wchar_t replacement_option[] = L"--lpr-exec-worker";

struct process_control {
    uint32_t pid, candidate_pid, host;
    HANDLE supervisor;
    HANDLE request, response, ready, commit, retire, drained;
    HANDLE namespace_section, namespace_mutex, wake;
    HANDLE candidate_lifetime, candidate_done;
    int result, candidate_status;
    DWORD socket_target;
    int socket_result;
    bool fork_ready, retired, logical_exit;
    unsigned logical_status;
    unsigned exit_signal;
    struct win7_exec_image image;
};

enum { WIN7_MAX_PROCESSES = 4096, MAX_FUTEX_WAITERS = 4096, CONSOLE_LINES = 16, CONSOLE_LINE_BYTES = 4096 };

struct console_line {
    unsigned size, consumed;
    bool canonical;
    char bytes[CONSOLE_LINE_BYTES];
};

struct namespace_process {
    uint32_t pid, ppid, group, session, host;
    bool execed, exited, kill_requested;
};

struct shared_futex_waiter {
    struct win7_futex_key key;
    uint32_t id, pid, worker, mask;
    bool woken;
};

struct process_namespace {
    volatile LONG next_pid;
    uint64_t next_mapping;
    uint32_t next_futex_event, futex_extent;
    struct shared_futex_waiter futex_waiters[MAX_FUTEX_WAITERS];
    uint64_t token;
    unsigned process_count;
    uint32_t foreground;
    bool console;
    struct win7_termios terminal;
    unsigned input_epoch;
    unsigned line_first, line_count;
    struct console_line lines[CONSOLE_LINES];
    struct namespace_process processes[WIN7_MAX_PROCESSES];
};

struct process_signal {
    uint32_t sender, signo;
    int32_t code;
    uint32_t status, stop_epoch;
};

struct process_mailbox {
    HANDLE event, mutex, running, stopped, continued;
};

struct process_lifetime {
    unsigned status;
    FILETIME user_time, kernel_time;
    uint32_t signal_read, signal_write;
    uint32_t stop_status, stopped, continued, killed, continue_epoch;
    struct process_signal signals[WIN7_MAX_PENDING_SIGNALS];
};

struct inherited_child {
    uint32_t pid;
    HANDLE section, done;
    bool notified;
};

struct native_worker {
    struct native_worker *next;
    HANDLE bootstrap, process, termination_wait;
    HANDLE completion, lifetime_section;
    struct process_lifetime *lifetime;
    struct process_mailbox mailbox;
    struct process_control *channel;
    bool retired;
};

static struct process_control *control;
static uint32_t next_host;
static struct process_namespace *space;
static HANDLE namespace_mutex;
static bool replacement;
static SRWLOCK worker_lock = SRWLOCK_INIT;
static SRWLOCK children_lock = SRWLOCK_INIT;
static HANDLE initial_lifetime_section;
static struct process_lifetime *initial_lifetime;
static struct process_mailbox initial_mailbox;
static HANDLE console_wake, console_readable, console_settings_event, console_output_mutex;
static HANDLE supervisor_wake;
static volatile LONG console_interrupt;

struct win7_child {
    struct win7_guest_process process;
    struct win7_child *next;
    uint32_t creator;
    HANDLE changed;
    HANDLE lifetime_section;
    struct process_lifetime *lifetime;
    struct process_mailbox mailbox;
    uint32_t refs;
    bool promoted;
    bool notified;
};

enum { PROCESS_OBJECT_NAME_CHARS = 48 };

static void process_object_name(uint32_t pid, wchar_t kind, wchar_t name[PROCESS_OBJECT_NAME_CHARS])
{
    static const wchar_t prefix[] = L"Local\\win7-lpr-";
    static const wchar_t digits[] = L"0123456789abcdef";
    wchar_t *out = name;
    for (unsigned i = 0; prefix[i]; ++i) *out++ = prefix[i];
    for (unsigned i = 16; i; --i) *out++ = digits[(space->token >> (4 * (i - 1))) & 15];
    for (unsigned i = 8; i; --i) *out++ = digits[(pid >> (4 * (i - 1))) & 15];
    *out++ = kind;
    *out = 0;
}

static void close_mailbox(struct process_mailbox *mailbox)
{
    if (mailbox->event) CloseHandle(mailbox->event);
    if (mailbox->mutex) CloseHandle(mailbox->mutex);
    if (mailbox->running) CloseHandle(mailbox->running);
    if (mailbox->stopped) CloseHandle(mailbox->stopped);
    if (mailbox->continued) CloseHandle(mailbox->continued);
}

static HANDLE open_process_event(uint32_t pid, wchar_t kind, bool create, bool signaled)
{
    wchar_t name[PROCESS_OBJECT_NAME_CHARS];
    process_object_name(pid, kind, name);
    return create ? CreateEventW(NULL, TRUE, signaled, name) :
                    OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
}

static bool open_mailbox(uint32_t pid, struct process_mailbox *mailbox, bool create)
{
    wchar_t name[PROCESS_OBJECT_NAME_CHARS];
    mailbox->event = open_process_event(pid, L'e', create, false);
    if (!mailbox->event) return false;
    process_object_name(pid, L'm', name);
    mailbox->mutex = create ? CreateMutexW(NULL, FALSE, name) :
                              OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, name);
    mailbox->running = open_process_event(pid, L'r', create, true);
    mailbox->stopped = open_process_event(pid, L't', create, false);
    mailbox->continued = open_process_event(pid, L'c', create, false);
    return mailbox->mutex && mailbox->running && mailbox->stopped && mailbox->continued;
}

static bool map_lifetime(uint32_t pid, struct process_mailbox *mailbox, HANDLE *section,
                         struct process_lifetime **lifetime, bool create)
{
    if (!open_mailbox(pid, mailbox, create)) return false;
    wchar_t name[PROCESS_OBJECT_NAME_CHARS];
    process_object_name(pid, L's', name);
    *section = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                          0, sizeof(**lifetime), name) :
                        OpenFileMappingW(FILE_MAP_WRITE, FALSE, name);
    if (!*section) return false;
    *lifetime = MapViewOfFile(*section, FILE_MAP_WRITE, 0, 0, sizeof(**lifetime));
    return *lifetime != NULL;
}

static bool lock_mailbox(const struct process_mailbox *mailbox)
{
    DWORD result = WaitForSingleObject(mailbox->mutex, INFINITE);
    return result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
}

static void lock_namespace(void)
{
    DWORD result = WaitForSingleObject(namespace_mutex, INFINITE);
    if (result != WAIT_OBJECT_0 && result != WAIT_ABANDONED) ExitProcess(125);
}

static struct namespace_process *find_process(uint32_t pid)
{
    for (unsigned i = 0; i < space->process_count; ++i)
        if (space->processes[i].pid == pid) return &space->processes[i];
    return NULL;
}

static bool group_exists(uint32_t group, uint32_t session)
{
    for (unsigned i = 0; i < space->process_count; ++i) {
        const struct namespace_process *process = &space->processes[i];
        if (process->group == group && (!session || process->session == session)) return true;
    }
    return false;
}

/* A Windows worker can still host vfork children that have separate
   Linux PIDs. Native termination is only valid when no such child is live. */
static bool worker_hosts_children(uint32_t host, uint32_t pid)
{
    for (unsigned i = 0; i < space->process_count; ++i) {
        const struct namespace_process *process = &space->processes[i];
        if (process->host == host && process->pid != pid && !process->exited) return true;
    }
    return false;
}

static void remove_process(struct namespace_process *process)
{
    *process = space->processes[--space->process_count];
}

static void forget_process(uint32_t pid)
{
    lock_namespace();
    struct namespace_process *process = find_process(pid);
    if (process) remove_process(process);
    ReleaseMutex(namespace_mutex);
}

static bool register_child(uint32_t pid, uint32_t parent_pid)
{
    lock_namespace();
    struct namespace_process *parent = find_process(parent_pid);
    bool available = parent && parent->host == control->host && !parent->kill_requested &&
                     (parent_pid != control->pid || !__atomic_load_n(&control->retired, __ATOMIC_ACQUIRE)) &&
                     space->process_count < WIN7_MAX_PROCESSES;
    if (available) {
        space->processes[space->process_count++] = (struct namespace_process){
            .pid = pid, .ppid = parent_pid, .group = parent->group,
            .session = parent->session, .host = parent->host,
        };
    }
    ReleaseMutex(namespace_mutex);
    return available;
}

static void trim_futex_waiters(void)
{
    while (space->futex_extent && !space->futex_waiters[space->futex_extent - 1].id)
        --space->futex_extent;
}

static void retire_worker_futexes(DWORD worker)
{
    if (!worker) return;
    for (unsigned i = 0; i < space->futex_extent; ++i) {
        if (space->futex_waiters[i].worker == worker) space->futex_waiters[i].id = 0;
    }
    trim_futex_waiters();
}

static void finish_process(uint32_t pid, uint32_t host)
{
    lock_namespace();
    for (unsigned i = 0; i < space->futex_extent; ++i) {
        struct shared_futex_waiter *waiter = &space->futex_waiters[i];
        if (!waiter->id) continue;
        const struct namespace_process *guest = host ? find_process(waiter->pid) : NULL;
        if (waiter->pid == pid || (guest && guest->host == host)) waiter->id = 0;
    }
    trim_futex_waiters();
    for (unsigned i = 0; i < space->process_count; ++i) {
        struct namespace_process *process = &space->processes[i];
        const struct namespace_process *parent = host ? find_process(process->ppid) : NULL;
        if (process->ppid == pid || (parent && parent->host == host)) process->ppid = 1;
    }
    for (unsigned i = 0; i < space->process_count;) {
        struct namespace_process *process = &space->processes[i];
        if (process->pid == pid) process->exited = true;
        if (host && process->host == host && !process->exited) {
            /* An unexpected native exit can also kill resident vfork
               children whose parent has already moved to another worker. */
            HANDLE done = open_process_event(process->pid, L'd', false, false);
            wchar_t name[PROCESS_OBJECT_NAME_CHARS];
            process_object_name(process->pid, L's', name);
            HANDLE section = OpenFileMappingW(FILE_MAP_WRITE, FALSE, name);
            struct process_lifetime *lifetime = section ?
                MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(*lifetime)) : NULL;
            if (lifetime) {
                lifetime->status = LPR_LINUX_SIGKILL;
                UnmapViewOfFile(lifetime);
            }
            if (section) CloseHandle(section);
            process->exited = true;
            if (done) {
                SetEvent(done);
                CloseHandle(done);
                HANDLE parent_event = process->ppid > 1 ?
                    open_process_event(process->ppid, L'e', false, false) : NULL;
                if (parent_event) {
                    SetEvent(parent_event);
                    CloseHandle(parent_event);
                }
            }
        }
        if (process->exited && process->ppid == 1) remove_process(process);
        else ++i;
    }
    ReleaseMutex(namespace_mutex);
}

static void release_child(struct win7_child *child)
{
    if (__atomic_sub_fetch(&child->refs, 1, __ATOMIC_ACQ_REL)) return;
    if (child->changed) CloseHandle(child->changed);
    if (child->lifetime_section) CloseHandle(child->lifetime_section);
    if (child->lifetime) UnmapViewOfFile(child->lifetime);
    close_mailbox(&child->mailbox);
    HeapFree(GetProcessHeap(), 0, child);
}

static void retain_child(struct win7_child *child)
{
    __atomic_fetch_add(&child->refs, 1, __ATOMIC_RELAXED);
}

static void unlink_child(struct win7_guest_process *parent, struct win7_child *child)
{
    struct win7_child **slot = &parent->children;
    while (*slot && *slot != child) slot = &(*slot)->next;
    if (*slot) {
        *slot = child->next;
        __atomic_fetch_sub(&parent->child_count, 1, __ATOMIC_RELEASE);
        release_child(child);
    }
}

uint32_t win7_process_pid(void)
{
    return win7_current_process()->pid;
}

uint32_t win7_process_ppid(void)
{
    lock_namespace();
    const struct namespace_process *process = find_process(win7_process_pid());
    uint32_t parent = process ? process->ppid : 1;
    ReleaseMutex(namespace_mutex);
    return parent;
}

int64_t win7_process_get_group(int32_t pid, bool session)
{
    if (pid < 0) return -3;
    uint32_t target = pid ? (uint32_t)pid : win7_process_pid();
    lock_namespace();
    const struct namespace_process *process = find_process(target);
    int64_t result = process ? (int64_t)(session ? process->session : process->group) : -3;
    ReleaseMutex(namespace_mutex);
    return result;
}

int64_t win7_process_set_group(int32_t pid, int32_t group)
{
    if (group < 0 || pid < 0) return -22;
    uint32_t self = win7_process_pid();
    uint32_t target = pid ? (uint32_t)pid : self;
    uint32_t requested = group ? (uint32_t)group : target;
    lock_namespace();
    const struct namespace_process *caller = find_process(self);
    struct namespace_process *process = find_process(target);
    int status = -3;
    if (caller && process && (target == self || process->ppid == self)) {
        if (process->session != caller->session || process->session == target) status = -1;
        else if (target != self && process->execed) status = -13;
        else if (requested != target && !group_exists(requested, caller->session)) status = -1;
        else {
            process->group = requested;
            status = 0;
        }
    }
    ReleaseMutex(namespace_mutex);
    return status;
}

int64_t win7_process_set_session(void)
{
    uint32_t self = win7_process_pid();
    lock_namespace();
    struct namespace_process *process = find_process(self);
    int64_t result = -1;
    if (process && !group_exists(self, 0)) {
        process->group = self;
        process->session = self;
        result = self;
    }
    ReleaseMutex(namespace_mutex);
    return result;
}

struct win7_guest_process *win7_initial_process(void)
{
    return &initial_process;
}

struct win7_guest_process *win7_current_process(void)
{
    struct win7_guest_process *process = win7_thread_process();
    return process ? process : &initial_process;
}

uint32_t win7_alloc_linux_id(void)
{
    LONG id = InterlockedIncrement(&space->next_pid);
    /* Linux futex stores the owner TID below the flag bits. */
    return id > 2 && id < 0x400000 ? (uint32_t)id : 0;
}

uint64_t win7_process_shared_mapping_id(void)
{
    return __atomic_add_fetch(&space->next_mapping, 1, __ATOMIC_RELAXED);
}

int win7_process_queue_futex(const struct win7_futex_key *key, const uint32_t *address,
                             uint32_t value, uint32_t mask, struct win7_futex_wait *wait)
{
    lock_namespace();
    int result = -11;
    if (__atomic_load_n(address, __ATOMIC_ACQUIRE) != value) goto done;
    unsigned slot = 0;
    while (slot < space->futex_extent && space->futex_waiters[slot].id) ++slot;
    if (slot == MAX_FUTEX_WAITERS) goto done;

    uint32_t id = ++space->next_futex_event;
    if (!id) id = ++space->next_futex_event;
    HANDLE event = open_process_event(id, L'u', true, false);
    if (!event) {
        result = -12;
        goto done;
    }
    space->futex_waiters[slot] = (struct shared_futex_waiter){
        .key = *key, .id = id, .pid = win7_process_pid(), .worker = GetCurrentProcessId(), .mask = mask,
    };
    if (slot == space->futex_extent) ++space->futex_extent;
    *wait = (struct win7_futex_wait){.event = event, .slot = slot, .id = id};
    result = 0;
done:
    ReleaseMutex(namespace_mutex);
    return result;
}

int win7_process_finish_futex(const struct win7_futex_wait *wait, int result)
{
    lock_namespace();
    struct shared_futex_waiter *waiter = &space->futex_waiters[wait->slot];
    if (waiter->id == wait->id) {
        if (waiter->woken) result = 0;
        waiter->id = 0;
        trim_futex_waiters();
    }
    ReleaseMutex(namespace_mutex);
    CloseHandle(wait->event);
    return result;
}

static bool same_futex(const struct win7_futex_key *a, const struct win7_futex_key *b)
{
    return a->device == b->device && a->object == b->object && a->offset == b->offset;
}

int win7_process_wake_futex(const struct win7_futex_key *key, uint32_t count, uint32_t mask,
                            const struct win7_futex_key *target, uint32_t requeue,
                            const uint32_t *address, uint32_t expected)
{
    lock_namespace();
    if (address && __atomic_load_n(address, __ATOMIC_ACQUIRE) != expected) {
        ReleaseMutex(namespace_mutex);
        return -11;
    }
    unsigned woken = 0, moved = 0;
    for (unsigned i = 0; i < space->futex_extent && (woken < count || moved < requeue); ++i) {
        struct shared_futex_waiter *waiter = &space->futex_waiters[i];
        if (!waiter->id || waiter->woken || !(waiter->mask & mask) ||
            !same_futex(key, &waiter->key)) continue;
        if (woken == count) {
            waiter->key = *target;
            ++moved;
            continue;
        }
        HANDLE event = open_process_event(waiter->id, L'u', false, false);
        if (!event) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND) waiter->id = 0;
            continue;
        }
        if (SetEvent(event)) {
            waiter->woken = true;
            ++woken;
        }
        CloseHandle(event);
    }
    trim_futex_waiters();
    ReleaseMutex(namespace_mutex);
    return (int)(woken + moved);
}

static int send_process_signal(struct namespace_process *process, const lpr_linux_siginfo_t *info);

static void notify_job_state(uint32_t parent, uint32_t child, unsigned signal, int code)
{
    struct namespace_process *process = find_process(parent);
    if (!process) return;
    lpr_linux_siginfo_t info = {.si_signo = LPR_LINUX_SIGCHLD, .si_code = code};
    info.payload[0] = child;
    info.payload[1] = signal;
    send_process_signal(process, &info);
}

static int send_process_signal(struct namespace_process *process, const lpr_linux_siginfo_t *info)
{
    if (!info->si_signo || process->exited) return 0;
    uint32_t pid = process->pid;
    wchar_t name[PROCESS_OBJECT_NAME_CHARS];
    process_object_name(pid, L's', name);
    HANDLE section = OpenFileMappingW(FILE_MAP_WRITE, FALSE, name);
    if (!section) return GetLastError() == ERROR_FILE_NOT_FOUND ? -3 : -5;
    struct process_lifetime *lifetime = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(*lifetime));
    int status = -5;
    bool resumed = false;
    struct process_mailbox mailbox = {0};
    if (!lifetime || !open_mailbox(pid, &mailbox, false) || !lock_mailbox(&mailbox)) goto done;
    if (info->si_signo == LPR_LINUX_SIGCONT) {
        __atomic_fetch_add(&lifetime->continue_epoch, 1, __ATOMIC_ACQ_REL);
        resumed = __atomic_exchange_n(&lifetime->stopped, 0, __ATOMIC_ACQ_REL) != 0;
        if (resumed) {
            lifetime->stop_status = 0;
            ResetEvent(mailbox.stopped);
            lifetime->continued = 1;
            SetEvent(mailbox.continued);
            SetEvent(mailbox.running);
        }
    } else if (info->si_signo == LPR_LINUX_SIGKILL) {
        process->kill_requested = true;
        __atomic_store_n(&lifetime->killed, 1, __ATOMIC_RELEASE);
        SetEvent(mailbox.running);
        SetEvent(mailbox.event);
        SetEvent(control ? control->wake : supervisor_wake);
        status = 0;
        ReleaseMutex(mailbox.mutex);
        goto done;
    }
    uint32_t read = __atomic_load_n(&lifetime->signal_read, __ATOMIC_RELAXED);
    uint32_t write = __atomic_load_n(&lifetime->signal_write, __ATOMIC_RELAXED);
    uint32_t stop_epoch = __atomic_load_n(&lifetime->continue_epoch, __ATOMIC_ACQUIRE);
    uint32_t pos = read;
    if (info->si_signo < 32) {
        while (pos != write) {
            const struct process_signal *packet = &lifetime->signals[pos % WIN7_MAX_PENDING_SIGNALS];
            if (packet->signo == (uint32_t)info->si_signo &&
                (!win7_signal_is_stop(packet->signo) || packet->stop_epoch == stop_epoch)) break;
            ++pos;
        }
    } else pos = write;
    if (pos != write) status = 0;
    else if (write - read == WIN7_MAX_PENDING_SIGNALS) status = -11;
    else {
        lifetime->signals[write % WIN7_MAX_PENDING_SIGNALS] = (struct process_signal){
            .sender = (uint32_t)info->payload[0], .signo = info->si_signo,
            .code = info->si_code, .status = (uint32_t)info->payload[1],
            .stop_epoch = stop_epoch,
        };
        if (SetEvent(mailbox.event)) {
            __atomic_store_n(&lifetime->signal_write, write + 1, __ATOMIC_RELEASE);
            status = 0;
        }
    }
    ReleaseMutex(mailbox.mutex);
done:
    if (resumed) notify_job_state(process->ppid, pid, LPR_LINUX_SIGCONT, 6);
    close_mailbox(&mailbox);
    if (lifetime) UnmapViewOfFile(lifetime);
    CloseHandle(section);
    return status;
}

int win7_process_send_signal(uint32_t pid, const lpr_linux_siginfo_t *info)
{
    lock_namespace();
    struct namespace_process *process = find_process(pid);
    int result = process ? send_process_signal(process, info) : -3;
    ReleaseMutex(namespace_mutex);
    return result;
}

int win7_process_signal_group(int32_t selector, const lpr_linux_siginfo_t *info)
{
    if (selector == INT32_MIN) return -3;
    uint32_t self = win7_process_pid();
    lock_namespace();
    const struct namespace_process *caller = find_process(self);
    if (!caller) {
        ReleaseMutex(namespace_mutex);
        return -3;
    }
    uint32_t group = selector ? (uint32_t)-selector : caller->group;
    int result = -3;
    for (unsigned i = 0; i < space->process_count; ++i) {
        struct namespace_process *process = &space->processes[i];
        if (selector == -1 ? process->pid == self : process->group != group) continue;
        int sent = send_process_signal(process, info);
        if (sent == 0 || result == -3) result = sent;
    }
    ReleaseMutex(namespace_mutex);
    return result;
}

int64_t win7_process_terminal_group(int32_t group, bool set)
{
    uint32_t self = win7_process_pid();
    lock_namespace();
    const struct namespace_process *process = find_process(self);
    int64_t result = -25;
    if (space->console && process && process->session == 2) {
        if (!set) result = space->foreground;
        else if (group <= 0) result = -22;
        else if (!group_exists(group, process->session)) result = -1;
        else {
            space->foreground = group;
            result = 0;
        }
    }
    ReleaseMutex(namespace_mutex);
    return result;
}

static BOOL WINAPI console_control(DWORD event)
{
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    if (console_wake) {
        InterlockedExchange(&console_interrupt, 1);
        SetEvent(console_wake);
    }
    return TRUE;
}

static void flush_console_input(void)
{
    ++space->input_epoch;
    space->line_first = space->line_count = 0;
    ResetEvent(console_readable);
    SetEvent(console_settings_event);
}

void win7_console_signal(unsigned signal)
{
    lock_namespace();
    if (!(space->terminal.local & WIN7_NOFLSH)) flush_console_input();
    lpr_linux_siginfo_t info = {.si_signo = signal, .si_code = 128}; /* SI_KERNEL */
    for (unsigned i = 0; i < space->process_count; ++i) {
        struct namespace_process *process = &space->processes[i];
        if (process->session == 2 && process->group == space->foreground)
            send_process_signal(process, &info);
    }
    ReleaseMutex(namespace_mutex);
}

void win7_console_submit(const char *bytes, size_t size, bool canonical, unsigned epoch)
{
    lock_namespace();
    if (epoch == space->input_epoch && size <= CONSOLE_LINE_BYTES) {
        struct console_line *line = NULL;
        if (!canonical && space->line_count) {
            unsigned last = (space->line_first + space->line_count - 1) % CONSOLE_LINES;
            struct console_line *tail = &space->lines[last];
            if (!tail->canonical && sizeof(tail->bytes) - tail->size >= size) line = tail;
        }
        if (!line && space->line_count < CONSOLE_LINES) {
            unsigned slot = (space->line_first + space->line_count++) % CONSOLE_LINES;
            line = &space->lines[slot];
            line->size = line->consumed = 0;
            line->canonical = canonical;
        }
        if (line) {
            if (size) __builtin_memcpy(line->bytes + line->size, bytes, size);
            line->size += size;
            SetEvent(console_readable);
        }
    }
    ReleaseMutex(namespace_mutex);
}

HANDLE win7_process_console_input(void)
{
    return console_readable;
}

static HANDLE open_console_output_mutex(uint32_t pid, bool create)
{
    wchar_t name[PROCESS_OBJECT_NAME_CHARS];
    process_object_name(pid, L'b', name);
    return create ? CreateMutexW(NULL, FALSE, name) :
                    OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, name);
}

bool win7_console_output_lock(void)
{
    DWORD result = WaitForSingleObject(console_output_mutex, INFINITE);
    return result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
}

void win7_console_output_unlock(void)
{
    ReleaseMutex(console_output_mutex);
}

int win7_console_check_write(uint32_t local)
{
    if (!(local & WIN7_TOSTOP)) return 0;
    int64_t foreground = win7_process_terminal_group(0, false);
    if (foreground < 0 || foreground == win7_process_get_group(0, false) ||
        win7_signal_blocked_or_ignored(LPR_LINUX_SIGTTOU)) return 0;
    int64_t result = win7_kill(0, 0, LPR_LINUX_SIGTTOU, false);
    return result < 0 ? (int)result : WIN7_RESTART_SYSCALL;
}

unsigned win7_console_settings(struct win7_termios *settings, bool acknowledge)
{
    lock_namespace();
    *settings = space->terminal;
    unsigned epoch = space->input_epoch;
    if (acknowledge) ResetEvent(console_settings_event);
    ReleaseMutex(namespace_mutex);
    return epoch;
}

bool win7_console_read_record(HANDLE input, INPUT_RECORD *record, DWORD *count,
                              struct win7_termios *settings, unsigned *epoch)
{
    lock_namespace();
    /* TCSETSF can empty the Windows buffer after its handle became ready. */
    bool ok = PeekConsoleInputW(input, record, 1, count) &&
              (!*count || ReadConsoleInputW(input, record, 1, count));
    *settings = space->terminal;
    *epoch = space->input_epoch;
    ReleaseMutex(namespace_mutex);
    return ok;
}

int win7_console_set_settings(const struct win7_termios *settings, bool flush)
{
    if (!space->console) return -25;
    if (settings->line != 0) return -22; /* N_TTY */
    int64_t foreground = win7_process_terminal_group(0, false);
    if (foreground >= 0 && foreground != win7_process_get_group(0, false) &&
        !win7_signal_blocked_or_ignored(LPR_LINUX_SIGTTOU)) {
        int64_t result = win7_kill(0, 0, LPR_LINUX_SIGTTOU, false);
        return result < 0 ? result : WIN7_RESTART_SYSCALL;
    }
    HANDLE input = NULL;
    if (flush) {
        input = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (input == INVALID_HANDLE_VALUE) return -5;
    }
    lock_namespace();
    bool ok = !input || FlushConsoleInputBuffer(input);
    if (ok) {
        space->terminal = *settings;
        if (flush) flush_console_input();
        SetEvent(console_settings_event);
    }
    ReleaseMutex(namespace_mutex);
    if (input) CloseHandle(input);
    return ok ? 0 : -5;
}

static void deliver_console_interrupt(void)
{
    if (InterlockedExchange(&console_interrupt, 0)) win7_console_signal(2);
}

static HANDLE current_mailbox_event(void)
{
    const struct win7_child *child = win7_current_process()->record;
    return child ? child->mailbox.event : initial_mailbox.event;
}

uint32_t win7_process_continue_epoch(void)
{
    const struct win7_child *child = win7_current_process()->record;
    const struct process_lifetime *lifetime = child ? child->lifetime : initial_lifetime;
    return __atomic_load_n(&lifetime->continue_epoch, __ATOMIC_ACQUIRE);
}

static size_t read_console_line(char *buffer, size_t size)
{
    struct console_line *line = &space->lines[space->line_first];
    unsigned left = line->size - line->consumed;
    unsigned count = size < left ? (unsigned)size : left;
    if (count) __builtin_memcpy(buffer, line->bytes + line->consumed, count);
    line->consumed += count;
    if (line->consumed == line->size) {
        space->line_first = (space->line_first + 1) % CONSOLE_LINES;
        if (!--space->line_count) ResetEvent(console_readable);
    }
    return count;
}

int64_t win7_process_read_console(char *buffer, size_t size, bool nonblock)
{
    if (!win7_guest_memory(buffer, size, true)) return -14;
    uint32_t pid = win7_process_pid();
    size_t copied = 0;
    uint64_t deadline = 0;
    for (;;) {
        win7_process_checkpoint();
        lock_namespace();
        const struct namespace_process *guest = find_process(pid);
        if (guest && guest->session == 2 && guest->group != space->foreground) {
            ReleaseMutex(namespace_mutex);
            if (copied) return (int64_t)copied;
            if (win7_signal_blocked_or_ignored(LPR_LINUX_SIGTTIN)) return -5;
            int64_t result = win7_kill(0, 0, LPR_LINUX_SIGTTIN, false);
            return result < 0 ? result : WIN7_RESTART_SYSCALL;
        }
        bool canonical = (space->terminal.local & WIN7_ICANON) != 0;
        bool available = space->line_count != 0;
        bool eof = false;
        size_t before = copied;
        while (space->line_count && copied < size) {
            size_t count = read_console_line(buffer + copied, size - copied);
            copied += count;
            if (canonical || !count) {
                eof = !count;
                break;
            }
        }
        unsigned minimum = space->terminal.cc[WIN7_VMIN];
        unsigned delay = space->terminal.cc[WIN7_VTIME] * 100;
        ReleaseMutex(namespace_mutex);

        if (copied == size || eof || (canonical && (available || copied))) return (int64_t)copied;
        if (nonblock) return copied ? (int64_t)copied : -11;
        if (!canonical && ((copied && copied >= minimum) || (!minimum && !delay)))
            return (int64_t)copied;
        DWORD wait = 50; /* Recheck settings on an already blocked read. */
        if (!canonical && delay && (!minimum || copied)) {
            uint64_t now = GetTickCount64();
            if (!deadline || copied > before) deadline = now + delay;
            if (now >= deadline) return (int64_t)copied;
            if (deadline - now < wait) wait = (DWORD)(deadline - now);
        } else deadline = 0;
        int result = win7_process_wait_io(console_readable, wait);
        if (result == -4) return copied ? (int64_t)copied : WIN7_RESTART_SYSCALL;
        if (result && result != -110) return copied ? (int64_t)copied : result;
    }
}

bool win7_process_image_retired(void)
{
    return win7_current_process() == &initial_process &&
           __atomic_load_n(&control->retired, __ATOMIC_ACQUIRE);
}

static HANDLE current_retirement_event(void)
{
    return win7_current_process() == &initial_process ? control->retire : NULL;
}

bool win7_process_interrupt_pending(const struct win7_guest_process *guest)
{
    const struct process_lifetime *lifetime = guest->record ? guest->record->lifetime : initial_lifetime;
    return (guest == &initial_process && __atomic_load_n(&control->retired, __ATOMIC_ACQUIRE)) ||
           __atomic_load_n(&lifetime->signal_write, __ATOMIC_ACQUIRE) !=
               __atomic_load_n(&lifetime->signal_read, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&lifetime->stopped, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&lifetime->killed, __ATOMIC_ACQUIRE);
}

void win7_process_checkpoint(void)
{
    const struct win7_child *child = win7_current_process()->record;
    const struct process_lifetime *lifetime = child ? child->lifetime : initial_lifetime;
    const struct process_mailbox *mailbox = child ? &child->mailbox : &initial_mailbox;
    HANDLE retirement = current_retirement_event();
    for (;;) {
        if (win7_process_image_retired()) win7_exit_current(0);
        if (__atomic_load_n(&lifetime->killed, __ATOMIC_ACQUIRE))
            win7_process_exit(0, LPR_LINUX_SIGKILL);
        if (!__atomic_load_n(&lifetime->stopped, __ATOMIC_ACQUIRE)) return;
        HANDLE events[] = {mailbox->running, retirement};
        DWORD waited = WaitForMultipleObjects(retirement ? 2 : 1, events, FALSE, INFINITE);
        if (waited == WAIT_FAILED) win7_process_exit(125, 0);
    }
}

void win7_process_stop(unsigned signal, uint32_t continue_epoch)
{
    struct win7_guest_process *guest = win7_current_process();
    struct win7_child *child = guest->record;
    struct process_lifetime *lifetime = child ? child->lifetime : initial_lifetime;
    const struct process_mailbox *mailbox = child ? &child->mailbox : &initial_mailbox;
    lock_namespace();
    if (continue_epoch == win7_process_continue_epoch() &&
        !__atomic_load_n(&lifetime->stopped, __ATOMIC_ACQUIRE)) {
        ResetEvent(mailbox->running);
        lifetime->stop_status = (signal << 8) | 0x7f;
        lifetime->continued = 0;
        ResetEvent(mailbox->continued);
        __atomic_store_n(&lifetime->stopped, 1, __ATOMIC_RELEASE);
        SetEvent(mailbox->stopped);
        const struct namespace_process *process = find_process(guest->pid);
        if (process) notify_job_state(process->ppid, guest->pid, signal, 5);
    }
    ReleaseMutex(namespace_mutex);
    win7_process_checkpoint();
}

static bool collect_remote_signals(bool notified)
{
    struct win7_child *child = win7_current_process()->record;
    struct process_lifetime *lifetime = child ? child->lifetime : initial_lifetime;
    const struct process_mailbox *mailbox = child ? &child->mailbox : &initial_mailbox;
    uint32_t write = __atomic_load_n(&lifetime->signal_write, __ATOMIC_ACQUIRE);
    if (write == __atomic_load_n(&lifetime->signal_read, __ATOMIC_RELAXED) && !notified) return true;
    /* Once exec snapshots the local pending queue, leave new signals in
       the shared inbox until the old image is retired or exec fails. */
    AcquireSRWLockShared(&worker_lock);
    if (win7_process_image_retired()) {
        ReleaseSRWLockShared(&worker_lock);
        win7_exit_current(0);
    }
    if (!lock_mailbox(mailbox)) {
        ReleaseSRWLockShared(&worker_lock);
        return false;
    }
    write = __atomic_load_n(&lifetime->signal_write, __ATOMIC_RELAXED);
    uint32_t read = __atomic_load_n(&lifetime->signal_read, __ATOMIC_RELAXED);
    while (read != write) {
        const struct process_signal *packet = &lifetime->signals[read % WIN7_MAX_PENDING_SIGNALS];
        lpr_linux_siginfo_t info = {.si_signo = packet->signo, .si_code = packet->code};
        if (packet->code != 128) info.payload[0] = (uint64_t)WIN7_GUEST_UID << 32 | packet->sender;
        info.payload[1] = packet->status;
        bool obsolete_stop = win7_signal_is_stop(packet->signo) &&
            packet->stop_epoch != __atomic_load_n(&lifetime->continue_epoch, __ATOMIC_ACQUIRE);
        if (!obsolete_stop && win7_signal_process_event(&info) == -11) break;
        __atomic_store_n(&lifetime->signal_read, ++read, __ATOMIC_RELEASE);
    }
    if (read == write) ResetEvent(mailbox->event);
    ReleaseMutex(mailbox->mutex);
    ReleaseSRWLockShared(&worker_lock);
    return read == write;
}

void win7_process_collect_remote_signals(void)
{
    collect_remote_signals(false);
}

void win7_process_reparent_children(struct win7_guest_process *process, uint32_t old_tid, uint32_t new_tid)
{
    AcquireSRWLockExclusive(&children_lock);
    for (struct win7_child *child = process->children; child; child = child->next)
        if (child->creator == old_tid) child->creator = new_tid;
    win7_signal_wake_waiters();
    ReleaseSRWLockExclusive(&children_lock);
}

int64_t win7_process_vfork(struct win7_syscall_frame *frame)
{
    struct win7_guest_process *parent = win7_current_process();
    uint32_t id = win7_alloc_linux_id();
    if (!id) return -11;
    struct win7_child *child = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*child));
    if (!child) return -12;
    child->changed = open_process_event(id, L'd', true, false);
    map_lifetime(id, &child->mailbox, &child->lifetime_section, &child->lifetime, true);
    child->refs = 1;
    child->creator = win7_guest_tid();
    child->process = (struct win7_guest_process){
        .pid = id, .record = child,
        .vfs = win7_vfs_clone(), .signals = win7_signal_process_clone(),
    };
    bool allocated = child->changed && child->lifetime && child->process.vfs && child->process.signals;
    AcquireSRWLockExclusive(&children_lock);
    if (!allocated || !register_child(id, parent->pid)) {
        ReleaseSRWLockExclusive(&children_lock);
        win7_vfs_destroy(child->process.vfs);
        win7_signal_process_destroy(child->process.signals);
        release_child(child);
        return allocated ? -11 : -12;
    }

    struct win7_syscall_frame saved = *frame;
    struct win7_syscall_registers registers = *frame->regs;
    retain_child(child);
    child->next = parent->children;
    parent->children = child;
    __atomic_fetch_add(&parent->child_count, 1, __ATOMIC_RELEASE);
    win7_signal_wake_waiters();
    ReleaseSRWLockExclusive(&children_lock);
    retain_child(child);
    HANDLE native;
    int result = win7_thread_start_vfork(&child->process, frame, &native);
    if (result) {
        AcquireSRWLockExclusive(&children_lock);
        forget_process(id);
        unlink_child(parent, child);
        SetEvent(child->changed);
        ReleaseSRWLockExclusive(&children_lock);
        win7_vfs_destroy(child->process.vfs);
        win7_signal_process_destroy(child->process.signals);
        release_child(child);
    } else {
        HANDLE retirement = current_retirement_event();
        HANDLE events[] = {native, retirement};
        WaitForMultipleObjects(retirement ? 2 : 1, events, FALSE, INFINITE);
        CloseHandle(native);
        if (win7_process_image_retired()) {
            release_child(child);
            win7_exit_current(0);
        }
        *saved.regs = registers;
        *frame = saved;
    }
    release_child(child);
    return result ? result : (int64_t)id;
}

static void wake_parent(uint32_t pid)
{
    lock_namespace();
    const struct namespace_process *child = find_process(pid);
    HANDLE event = child && child->ppid > 1 ? open_process_event(child->ppid, L'e', false, false) : NULL;
    if (event) {
        SetEvent(event);
        CloseHandle(event);
    }
    ReleaseMutex(namespace_mutex);
}

void win7_process_thread_ended(struct win7_guest_process *process)
{
    struct win7_child *child = process->record;
    if (!child) {
        if (!win7_process_image_retired()) return;
        win7_vfs_retire_initial();
        win7_signals_retire_initial();
    } else {
        win7_vfs_destroy(process->vfs);
        win7_signal_process_destroy(process->signals);
    }
    AcquireSRWLockExclusive(&children_lock);
    while (process->children) {
        struct win7_child *orphan = process->children;
        unlink_child(process, orphan);
    }
    if (child && !child->promoted) {
        FILETIME created, ended;
        GetThreadTimes(GetCurrentThread(), &created, &ended, &child->lifetime->kernel_time,
                       &child->lifetime->user_time);
        finish_process(process->pid, 0);
        SetEvent(child->changed);
        wake_parent(process->pid);
    }
    ReleaseSRWLockExclusive(&children_lock);
    if (child) release_child(child);
    else {
        SetEvent(control->drained);
        SetEvent(control->wake);
    }
}

/* The namespace mutex serializes exit against exec commit. */
static void begin_process_exit(struct process_control *channel, unsigned status, unsigned signal,
                               bool keep_worker)
{
    channel->logical_exit = keep_worker;
    channel->logical_status = status;
    channel->exit_signal = signal;
    __atomic_store_n(&channel->retired, true, __ATOMIC_RELEASE);
    if (keep_worker) SetEvent(channel->retire);
}

_Noreturn void win7_process_exit(unsigned status, unsigned signal)
{
    struct win7_child *child = win7_current_process()->record;
    if (child) {
        AcquireSRWLockExclusive(&children_lock);
        child->lifetime->status = signal ? signal & 127 : (status & 255) << 8;
        ReleaseSRWLockExclusive(&children_lock);
        win7_exit_current(status);
    }
    lock_namespace();
    bool already_retiring = __atomic_load_n(&control->retired, __ATOMIC_ACQUIRE);
    bool keep_worker = worker_hosts_children(control->host, control->pid);
    if (!already_retiring) begin_process_exit(control, status, signal, keep_worker);
    ReleaseMutex(namespace_mutex);
    if (already_retiring || keep_worker) win7_exit_current(0);
    ExitProcess(signal ? 128 + signal : status);
}

struct wait_usage {
    int64_t user[2], system[2], counters[14];
};

static void cpu_time(FILETIME time, int64_t out[2])
{
    uint64_t ticks = (uint64_t)time.dwHighDateTime << 32 | time.dwLowDateTime;
    out[0] = ticks / 10000000;
    out[1] = ticks % 10000000 / 10;
}

static bool matches_child(const struct win7_guest_process *child, int32_t selector)
{
    if (selector == -1) return true;
    if (selector > 0) return child->pid == (uint32_t)selector;
    return win7_process_get_group(child->pid, false) == -(int64_t)selector;
}

static void notify_child(struct win7_child *child)
{
    if (child->notified) return;
    child->notified = true;
    unsigned status = child->lifetime->status;
    unsigned sig = status & 127;
    lpr_linux_siginfo_t info = {.si_signo = LPR_LINUX_SIGCHLD, .si_code = sig ? 2 : 1};
    info.payload[0] = (uint64_t)WIN7_GUEST_UID << 32 | child->process.pid;
    info.payload[1] = sig ? sig : (status >> 8);
    win7_signal_process_event(&info);
}

void win7_process_collect_signals(void)
{
    if (win7_process_image_retired()) return;
    struct win7_guest_process *parent = win7_current_process();
    if (!__atomic_load_n(&parent->child_count, __ATOMIC_ACQUIRE)) return;
    AcquireSRWLockExclusive(&children_lock);
    bool keep = win7_signal_keeps_children();
    struct win7_child *child = parent->children;
    while (child) {
        struct win7_child *next = child->next;
        if (WaitForSingleObject(child->changed, 0) == WAIT_OBJECT_0) {
            notify_child(child);
            if (!keep) {
                forget_process(child->process.pid);
                unlink_child(parent, child);
            }
        }
        child = next;
    }
    ReleaseSRWLockExclusive(&children_lock);
}

static int wait_for_signal_or_io(struct win7_signal_wait *signal, HANDLE ready, DWORD timeout)
{
    HANDLE events[4] = {signal->event};
    HANDLE retirement = current_retirement_event();
    uint64_t start = GetTickCount64();
    bool mailbox_woke = false;
    for (;;) {
        win7_process_checkpoint();
        bool drained = collect_remote_signals(mailbox_woke);
        win7_process_collect_signals();
        if (ready && WaitForSingleObject(ready, 0) == WAIT_OBJECT_0) return 0;
        if (win7_signal_wait_pending(signal)) return -4;
        DWORD remaining = timeout;
        if (timeout != INFINITE) {
            uint64_t elapsed = GetTickCount64() - start;
            if (elapsed >= timeout) return -110;
            remaining -= (DWORD)elapsed;
        }
        if (!drained && remaining > 20) remaining = 20;
        unsigned count = 1;
        if (drained) events[count++] = current_mailbox_event();
        if (retirement) events[count++] = retirement;
        if (ready) events[count++] = ready;
        DWORD result = WaitForMultipleObjects(count, events, FALSE, remaining);
        if (result == WAIT_FAILED) return -5;
        if (ready && result == WAIT_OBJECT_0 + count - 1 && !win7_process_image_retired()) return 0;
        mailbox_woke = drained && result == WAIT_OBJECT_0 + 1;
    }
}

int win7_process_wait_signal(struct win7_signal_wait *signal)
{
    int result = wait_for_signal_or_io(signal, NULL, INFINITE);
    return result == -4 ? 0 : result;
}

int win7_process_wait_io(HANDLE ready, DWORD timeout)
{
    struct win7_signal_wait signal;
    if (!win7_signal_wait_begin(&signal)) return -12;
    int result = wait_for_signal_or_io(&signal, ready, timeout);
    win7_signal_wait_end(&signal);
    return result;
}

enum { WNOHANG = 1, WUNTRACED = 2, WCONTINUED = 8,
       WNOTHREAD = 0x20000000u, WALL = 0x40000000u, WCLONE = 0x80000000u };

static unsigned take_job_status(struct win7_child *child, uint32_t options)
{
    unsigned status = 0;
    lock_namespace();
    if ((options & WUNTRACED) && child->lifetime->stop_status) {
        status = child->lifetime->stop_status;
        child->lifetime->stop_status = 0;
        ResetEvent(child->mailbox.stopped);
    } else if ((options & WCONTINUED) && child->lifetime->continued) {
        status = 0xffff;
        child->lifetime->continued = 0;
        ResetEvent(child->mailbox.continued);
    }
    ReleaseMutex(namespace_mutex);
    return status;
}

static int64_t wait_for_child(int32_t pid, int *status, uint32_t options, struct wait_usage *times,
                              struct win7_signal_wait *signal)
{
    struct win7_guest_process *parent = win7_current_process();
    bool mailbox_woke = false;
    uint32_t caller = win7_guest_tid();
    for (;;) {
        win7_process_checkpoint();
        bool drained = collect_remote_signals(mailbox_woke);
        win7_process_collect_signals();
        HANDLE handles[MAXIMUM_WAIT_OBJECTS] = {signal->event};
        HANDLE self = GetCurrentProcess();
        if (drained) handles[1] = current_mailbox_event();
        unsigned first_child = drained ? 2 : 1;
        HANDLE retirement = current_retirement_event();
        if (retirement) handles[first_child++] = retirement;
        unsigned count = first_child;
        bool found = false, overflow = false, failed = false;
        struct win7_child *reaped = NULL;
        int64_t changed_pid = 0;
        AcquireSRWLockExclusive(&children_lock);
        for (struct win7_child *child = parent->children; child; child = child->next) {
            /* The supported process creation forms all use SIGCHLD. */
            bool matches = (!(options & WCLONE) || (options & WALL)) &&
                           (!(options & WNOTHREAD) || child->creator == caller) &&
                           matches_child(&child->process, pid);
            found |= matches;
            if (matches && WaitForSingleObject(child->changed, 0) == WAIT_OBJECT_0) {
                reaped = child;
                break;
            }
            if (matches && (options & (WUNTRACED | WCONTINUED))) {
                unsigned changed_status = take_job_status(child, options);
                if (changed_status) {
                    *status = changed_status;
                    changed_pid = child->process.pid;
                    if (times) *times = (struct wait_usage){0};
                    break;
                }
            }
            if (options & WNOHANG) continue;
            /* Nonmatching children can still interrupt this wait through
               SIGCHLD. Ignore completions that have already notified us. */
            if (!matches && child->notified) continue;
            HANDLE events[] = {child->changed,
                matches && (options & WUNTRACED) ? child->mailbox.stopped : NULL,
                matches && (options & WCONTINUED) ? child->mailbox.continued : NULL};
            for (unsigned i = 0; i < sizeof(events) / sizeof(*events); ++i) {
                if (!events[i]) continue;
                if (count == MAXIMUM_WAIT_OBJECTS) {
                    overflow = true;
                    break;
                }
                if (!DuplicateHandle(self, events[i], self, &handles[count], 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                    failed = true;
                    break;
                }
                ++count;
            }
            if (failed) break;
        }
        int64_t result = failed ? -5 : !found ? -10 : changed_pid;
        if (reaped) {
            notify_child(reaped);
            result = reaped->process.pid;
            *status = reaped->lifetime->status;
            if (times) {
                *times = (struct wait_usage){0};
                cpu_time(reaped->lifetime->user_time, times->user);
                cpu_time(reaped->lifetime->kernel_time, times->system);
            }
            forget_process(reaped->process.pid);
            unlink_child(parent, reaped);
        }
        ReleaseSRWLockExclusive(&children_lock);
        DWORD waited = WAIT_OBJECT_0;
        if (!result && !(options & WNOHANG)) {
            if (win7_signal_wait_pending(signal)) result = -4;
            else waited = WaitForMultipleObjects(count, handles, FALSE, overflow || !drained ? 20 : INFINITE);
        }
        for (unsigned i = first_child; i < count; ++i) CloseHandle(handles[i]);
        if (result || (options & WNOHANG)) return result;
        if (waited == WAIT_FAILED) return -5;
        mailbox_woke = drained && waited == WAIT_OBJECT_0 + 1;
    }
}

int64_t win7_process_wait4(int32_t pid, int *status, uint32_t options, void *usage,
                          struct win7_syscall_frame *frame)
{
    if (options & ~(WNOHANG | WUNTRACED | WCONTINUED | WNOTHREAD | WALL | WCLONE)) return -22;
    if (pid == INT32_MIN) return -3;
    if (pid == 0) {
        int64_t group = win7_process_get_group(0, false);
        if (group < 0) return group;
        pid = (int32_t)-group;
    }
    int exit_status;
    struct wait_usage times;
    struct win7_signal_wait signal = {0};
    bool blocking = !(options & WNOHANG);
    int64_t result;
    for (;;) {
        if (blocking && !win7_signal_wait_begin(&signal)) return -12;
        result = wait_for_child(pid, &exit_status, options, usage ? &times : NULL, &signal);
        if (blocking) win7_signal_wait_end(&signal);
        if (result != -4) break;
        /* Another thread can consume a process-directed signal. If none
           remains to deliver here, resume the wait without exposing EINTR. */
        frame->result = (uint64_t)-4;
        win7_deliver_wait_signal((uintptr_t)frame);
    }
    if (result <= 0) return result;
    if (status) {
        if (!win7_guest_memory(status, sizeof(exit_status), true)) return -14;
        *status = exit_status;
    }
    if (usage) {
        if (!win7_guest_memory(usage, sizeof(times), true)) return -14;
        __builtin_memcpy(usage, &times, sizeof(times));
    }
    return result;
}

static bool append_arg(wchar_t **output, const wchar_t *end, const wchar_t *arg)
{
    /* In CommandLineToArgvW quoting, backslashes before a quote or the end
       of a quoted argument need doubling. */
    size_t length = lstrlenW(arg);
    if ((size_t)(end - *output) <= length * 2 + 3) return false;
    wchar_t *out = *output;
    *out++ = L'"';
    while (*arg) {
        size_t slashes = 0;
        while (*arg == L'\\') {
            ++slashes;
            ++arg;
        }
        if (*arg == L'"' || !*arg) slashes *= 2;
        if (*arg == L'"') ++slashes;
        while (slashes--) *out++ = L'\\';
        if (*arg) *out++ = *arg++;
    }
    *out++ = L'"';
    *out++ = L' ';
    *out = 0;
    *output = out;
    return true;
}

static void handle_to_hex(HANDLE handle, wchar_t out[17])
{
    static const wchar_t digits[] = L"0123456789abcdef";
    for (unsigned i = 0; i < 16; ++i)
        out[i] = digits[((uintptr_t)handle >> (60 - 4 * i)) & 15];
    out[16] = 0;
}

static HANDLE handle_from_hex(const wchar_t *hex)
{
    uintptr_t value = 0;
    for (unsigned i = 0; i < 16; ++i) {
        wchar_t ch = hex[i];
        if (ch >= L'0' && ch <= L'9') value = (value << 4) | (ch - L'0');
        else if (ch >= L'a' && ch <= L'f') value = (value << 4) | (ch - L'a' + 10);
        else return NULL;
    }
    return hex[16] == 0 ? (HANDLE)value : NULL;
}

static BOOL spawn_worker(const wchar_t *launcher, wchar_t *command,
                         const HANDLE *transfer, unsigned transfer_count,
                         bool suspended, PROCESS_INFORMATION *process)
{
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    void *attributes = HeapAlloc(GetProcessHeap(), 0, bytes);
    if (!attributes) return FALSE;
    HANDLE *handles = HeapAlloc(GetProcessHeap(), 0, (transfer_count + 3) * sizeof(*handles));
    if (!handles) {
        HeapFree(GetProcessHeap(), 0, attributes);
        return FALSE;
    }
    __builtin_memcpy(handles, transfer, transfer_count * sizeof(*handles));
    DWORD ids[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    STARTUPINFOEXW startup = {.StartupInfo = {.cb = sizeof(startup), .dwFlags = STARTF_USESTDHANDLES}};
    HANDLE *output[] = {&startup.StartupInfo.hStdInput, &startup.StartupInfo.hStdOutput,
                        &startup.StartupInfo.hStdError};
    unsigned count = transfer_count;
    BOOL launched = FALSE;
    bool initialized = InitializeProcThreadAttributeList(attributes, 1, 0, &bytes);
    if (!initialized) goto done;
    for (unsigned i = 0; i < 3; ++i) {
        HANDLE source = GetStdHandle(ids[i]);
        if (!source || source == INVALID_HANDLE_VALUE) {
            *output[i] = INVALID_HANDLE_VALUE;
            continue;
        }
        DWORD console_mode;
        if (GetConsoleMode(source, &console_mode)) {
            /* Win7 console handles are transferred by console startup. */
            *output[i] = source;
            continue;
        }
        HANDLE self = GetCurrentProcess(), duplicate;
        if (!DuplicateHandle(self, source, self, &duplicate, 0, TRUE, DUPLICATE_SAME_ACCESS))
            goto done;
        handles[count++] = duplicate;
        *output[i] = duplicate;
    }
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   handles, count * sizeof(*handles), NULL, NULL)) goto done;
    startup.lpAttributeList = attributes;
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | (suspended ? CREATE_SUSPENDED : 0);
    launched = CreateProcessW(launcher, command, NULL, NULL, TRUE,
                              flags, NULL, NULL, &startup.StartupInfo, process);
done:
    for (unsigned i = transfer_count; i < count; ++i) CloseHandle(handles[i]);
    if (initialized) DeleteProcThreadAttributeList(attributes);
    HeapFree(GetProcessHeap(), 0, attributes);
    HeapFree(GetProcessHeap(), 0, handles);
    return launched;
}

static void terminate_worker(HANDLE process);

static int transfer_exec_sockets(struct native_worker *source, struct native_worker *target,
                                 const PROCESS_INFORMATION *candidate)
{
    struct process_control *request = source->channel;
    /* The source owns the Winsock descriptors. Give it the suspended
       candidate's native PID, then wait for it to publish the protocol info. */
    request->socket_target = candidate->dwProcessId;
    if (!SetEvent(request->response)) {
        request->socket_target = 0;
        return -5;
    }
    HANDLE waiting[] = {source->process, candidate->hProcess, request->request};
    DWORD waited = WaitForMultipleObjects(3, waiting, FALSE, INFINITE);
    request->socket_target = 0;
    if (waited != WAIT_OBJECT_0 + 2) return -5;
    if (request->socket_result) return request->socket_result;
    if (source != target) {
        for (unsigned fd = 0; fd < WIN7_FD_COUNT; ++fd)
            if (request->image.fds[fd].kind == WIN7_EXEC_FD_SOCKET)
                target->channel->image.fds[fd].socket_info = request->image.fds[fd].socket_info;
    }
    return ResumeThread(candidate->hThread) == (DWORD)-1 ? -5 : 0;
}

static int start_worker(const wchar_t *launcher, int argc, wchar_t **argv,
                        struct native_worker *target, struct native_worker *source, HANDLE *child)
{
    enum { COMMAND_CHARS = 32767 };
    wchar_t *command = HeapAlloc(GetProcessHeap(), 0, COMMAND_CHARS * sizeof(*command));
    if (!command) return -12;
    bool exec = source != NULL;
    int result = -11;
    wchar_t hex[17], *out = command, *end = command + COMMAND_CHARS;
    handle_to_hex(target->bootstrap, hex);
    bool valid = append_arg(&out, end, launcher) &&
                 append_arg(&out, end, exec ? replacement_option : worker_option) &&
                 append_arg(&out, end, hex);
    for (int i = 1; valid && i < argc; ++i) valid = append_arg(&out, end, argv[i]);
    if (valid) {
        const struct process_control *launch = target->channel;
        unsigned child_count = exec ? launch->image.child_count : 0;
        HANDLE *transfer = HeapAlloc(GetProcessHeap(), 0,
                                      (WIN7_FD_COUNT * WIN7_EXEC_FD_HANDLES + 2 * WIN7_VIEW_COUNT + 14 +
                                       2 * child_count) * sizeof(*transfer));
        if (!transfer) {
            HeapFree(GetProcessHeap(), 0, command);
            return -12;
        }
        const HANDLE base_handles[] = {
            target->bootstrap, launch->supervisor, launch->request, launch->response,
            launch->ready, launch->commit, launch->retire, launch->drained,
            launch->namespace_section, launch->namespace_mutex, launch->wake,
        };
        __builtin_memcpy(transfer, base_handles, sizeof(base_handles));
        unsigned count = sizeof(base_handles) / sizeof(*base_handles);
        if (exec) {
            if (launch->image.executable) transfer[count++] = launch->image.executable;
            if (launch->image.fork_section) {
                transfer[count++] = launch->image.fork_section;
                for (unsigned i = 0; i < WIN7_VIEW_COUNT; ++i) {
                    HANDLE section = launch->image.shared_views[i].section;
                    HANDLE file = launch->image.shared_views[i].file;
                    if (section) transfer[count++] = section;
                    if (file) transfer[count++] = file;
                }
            }
            for (unsigned i = 0; i < WIN7_FD_COUNT; ++i) {
                const struct win7_exec_fd *fd = &launch->image.fds[i];
                for (unsigned j = 0; j < WIN7_EXEC_FD_HANDLES && fd->handles[j]; ++j)
                    transfer[count++] = fd->handles[j];
            }
        }
        if (child_count) {
            HANDLE section = launch->image.child_records;
            const struct inherited_child *records = MapViewOfFile(section, FILE_MAP_READ, 0, 0,
                                                                   child_count * sizeof(*records));
            if (!records) valid = false;
            else {
                transfer[count++] = section;
                for (unsigned i = 0; i < child_count; ++i) {
                    if (!records[i].section) continue;
                    transfer[count++] = records[i].section;
                    transfer[count++] = records[i].done;
                }
                UnmapViewOfFile(records);
            }
        }
        PROCESS_INFORMATION worker;
        out[-1] = 0;
        bool suspended = exec && launch->image.has_sockets;
        valid = valid && spawn_worker(launcher, command, transfer, count, suspended, &worker);
        HeapFree(GetProcessHeap(), 0, transfer);
        if (valid) {
            result = suspended ? transfer_exec_sockets(source, target, &worker) : 0;
            CloseHandle(worker.hThread);
            if (result) terminate_worker(worker.hProcess);
            else *child = worker.hProcess;
        }
    }
    HeapFree(GetProcessHeap(), 0, command);
    return result;
}

static void close_manifest_handles(struct process_control *channel, bool remote)
{
    HANDLE owner = channel->supervisor;
    HANDLE handles[WIN7_FD_COUNT * WIN7_EXEC_FD_HANDLES + 2 * WIN7_VIEW_COUNT + 2];
    unsigned count = 0;
    if (channel->image.executable) handles[count++] = channel->image.executable;
    if (channel->image.fork_section) {
        handles[count++] = channel->image.fork_section;
        for (unsigned i = 0; i < WIN7_VIEW_COUNT; ++i) {
            HANDLE section = channel->image.shared_views[i].section;
            HANDLE file = channel->image.shared_views[i].file;
            if (section) handles[count++] = section;
            if (file) handles[count++] = file;
        }
    }
    for (unsigned i = 0; i < WIN7_FD_COUNT; ++i) {
        const struct win7_exec_fd *fd = &channel->image.fds[i];
        for (unsigned j = 0; j < WIN7_EXEC_FD_HANDLES && fd->handles[j]; ++j)
            handles[count++] = fd->handles[j];
    }
    for (unsigned i = 0; i < count; ++i) {
        if (remote) DuplicateHandle(owner, handles[i], NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
        else CloseHandle(handles[i]);
    }
    if (!remote && channel->image.child_records) {
        HANDLE section = channel->image.child_records;
        unsigned child_count = channel->image.child_count;
        const struct inherited_child *records = MapViewOfFile(section, FILE_MAP_READ, 0, 0,
                                                               child_count * sizeof(*records));
        if (records) {
            for (unsigned i = 0; i < child_count; ++i) {
                if (records[i].section) CloseHandle(records[i].section);
                if (records[i].done) CloseHandle(records[i].done);
            }
            UnmapViewOfFile(records);
        }
        CloseHandle(section);
    }
}

static void close_worker(struct native_worker *worker)
{
    if (worker->termination_wait) UnregisterWaitEx(worker->termination_wait, INVALID_HANDLE_VALUE);
    if (worker->process) CloseHandle(worker->process);
    struct process_control *channel = worker->channel;
    if (channel) {
        if (channel->request) CloseHandle(channel->request);
        if (channel->response) CloseHandle(channel->response);
        if (channel->ready) CloseHandle(channel->ready);
        if (channel->commit) CloseHandle(channel->commit);
        if (channel->retire) CloseHandle(channel->retire);
        if (channel->drained) CloseHandle(channel->drained);
        UnmapViewOfFile(channel);
    }
    if (worker->bootstrap) CloseHandle(worker->bootstrap);
    if (worker->lifetime) UnmapViewOfFile(worker->lifetime);
    if (worker->lifetime_section) CloseHandle(worker->lifetime_section);
    if (worker->completion) CloseHandle(worker->completion);
    close_mailbox(&worker->mailbox);
    HeapFree(GetProcessHeap(), 0, worker);
}

static struct native_worker *allocate_worker(uint32_t pid, HANDLE supervisor,
                                               HANDLE namespace_section, HANDLE wake)
{
    struct native_worker *worker = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*worker));
    if (!worker) return NULL;
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    worker->bootstrap = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE,
                                            0, sizeof(struct process_control), NULL);
    if (!worker->bootstrap) goto failed;
    struct process_control *channel = MapViewOfFile(worker->bootstrap, FILE_MAP_WRITE, 0, 0,
                                                    sizeof(*channel));
    if (!channel) goto failed;
    worker->channel = channel;
    channel->pid = pid;
    channel->host = ++next_host;
    channel->supervisor = supervisor;
    channel->namespace_section = namespace_section;
    channel->namespace_mutex = namespace_mutex;
    channel->wake = wake;
    channel->request = CreateEventW(&inherit, FALSE, FALSE, NULL);
    channel->response = CreateEventW(&inherit, FALSE, FALSE, NULL);
    channel->ready = CreateEventW(&inherit, FALSE, FALSE, NULL);
    channel->commit = CreateEventW(&inherit, FALSE, FALSE, NULL);
    channel->retire = CreateEventW(&inherit, TRUE, FALSE, NULL);
    channel->drained = CreateEventW(&inherit, TRUE, FALSE, NULL);
    if (!channel->request || !channel->response || !channel->ready || !channel->commit ||
        !channel->retire || !channel->drained) goto failed;
    return worker;
failed:
    close_worker(worker);
    return NULL;
}

static VOID CALLBACK worker_finished(void *wake, BOOLEAN timed_out)
{
    (void)timed_out;
    SetEvent(wake);
}

static bool watch_worker(HANDLE process, HANDLE wake, HANDLE *wait)
{
    return RegisterWaitForSingleObject(wait, process, worker_finished, wake, INFINITE,
                                       WT_EXECUTEONLYONCE) != 0;
}

static void terminate_worker(HANDLE process)
{
    TerminateProcess(process, 125);
    WaitForSingleObject(process, INFINITE);
    CloseHandle(process);
}

static void add_cpu_time(FILETIME *to, FILETIME from)
{
    uint64_t value = ((uint64_t)to->dwHighDateTime << 32 | to->dwLowDateTime) +
                     ((uint64_t)from.dwHighDateTime << 32 | from.dwLowDateTime);
    *to = (FILETIME){(DWORD)value, (DWORD)(value >> 32)};
}

static void collect_times(struct native_worker *worker)
{
    if (!worker->lifetime) return;
    FILETIME created, ended, kernel, user;
    if (!GetProcessTimes(worker->process, &created, &ended, &kernel, &user)) return;
    add_cpu_time(&worker->lifetime->kernel_time, kernel);
    add_cpu_time(&worker->lifetime->user_time, user);
}

static void replace_worker(const wchar_t *launcher, struct native_worker *worker,
                           struct native_worker **workers)
{
    struct process_control *request = worker->channel;
    struct native_worker *next = allocate_worker(request->pid, request->supervisor,
                                                  request->namespace_section, request->wake);
    int error = -12;
    if (!next) {
        close_manifest_handles(request, false);
        goto failed;
    }
    struct process_control *candidate = next->channel;
    candidate->image = request->image;
    candidate->candidate_status = -5;
    error = start_worker(launcher, 0, NULL, next, worker, &next->process);
    close_manifest_handles(request, false);
    if (error) goto failed;
    HANDLE waiting[] = {worker->process, candidate->ready, next->process};
    DWORD result = WaitForMultipleObjects(3, waiting, FALSE, INFINITE);
    error = candidate->candidate_status ? candidate->candidate_status : -5;
    if (result != WAIT_OBJECT_0 + 1 || candidate->candidate_status ||
        !watch_worker(next->process, request->wake, &next->termination_wait)) goto failed;

    lock_namespace();
    struct namespace_process *process = find_process(request->pid);
    bool retained = worker_hosts_children(request->host, request->pid);
    bool committed = process && !process->kill_requested &&
        !__atomic_load_n(&request->retired, __ATOMIC_ACQUIRE) &&
        (retained || (TerminateProcess(worker->process, 0) &&
                      WaitForSingleObject(worker->process, INFINITE) == WAIT_OBJECT_0));
    if (committed) {
        worker->retired = true;
        __atomic_store_n(&request->retired, true, __ATOMIC_RELEASE);
        process->host = candidate->host;
        process->execed = true;
    }
    ReleaseMutex(namespace_mutex);
    if (!committed) goto failed;
    if (retained) {
        SetEvent(request->retire);
        request->result = 0;
        SetEvent(request->response);
        HANDLE retired[] = {worker->process, request->drained};
        WaitForMultipleObjects(2, retired, FALSE, INFINITE);
    }
    collect_times(worker);
    next->completion = worker->completion;
    next->lifetime_section = worker->lifetime_section;
    next->lifetime = worker->lifetime;
    next->mailbox = worker->mailbox;
    worker->completion = worker->lifetime_section = NULL;
    worker->lifetime = NULL;
    worker->mailbox = (struct process_mailbox){0};
    next->next = *workers;
    *workers = next;
    SetEvent(candidate->commit);
    return;

failed:
    if (next) {
        if (next->termination_wait) {
            UnregisterWaitEx(next->termination_wait, INVALID_HANDLE_VALUE);
            next->termination_wait = NULL;
        }
        if (next->process) {
            terminate_worker(next->process);
            next->process = NULL;
        }
        close_worker(next);
    }
    request->result = error;
    SetEvent(request->response);
}

static void promote_child(const wchar_t *launcher, struct native_worker *source,
                           struct native_worker **workers)
{
    struct process_control *request = source->channel;
    struct native_worker *child = allocate_worker(request->candidate_pid, request->supervisor,
                                                   request->namespace_section, request->wake);
    int error = -12;
    if (!child) goto failed;
    child->completion = request->candidate_done;
    child->lifetime_section = request->candidate_lifetime;
    child->lifetime = MapViewOfFile(child->lifetime_section, FILE_MAP_WRITE, 0, 0, sizeof(*child->lifetime));
    if (!child->lifetime || !open_mailbox(request->candidate_pid, &child->mailbox, false))
        goto failed;
    child->channel->image = request->image;
    child->channel->candidate_status = -5;
    HANDLE next;
    error = start_worker(launcher, 0, NULL, child, source, &next);
    if (error) goto failed;
    child->process = next;
    HANDLE waiting[] = {source->process, child->channel->ready, next};
    DWORD result = WaitForMultipleObjects(3, waiting, FALSE, INFINITE);
    if (result != WAIT_OBJECT_0 + 1 || child->channel->candidate_status) {
        error = child->channel->candidate_status ? child->channel->candidate_status : -5;
        goto failed;
    }
    error = -5;
    if (!watch_worker(next, request->wake, &child->termination_wait)) goto failed;
    lock_namespace();
    struct namespace_process *process = find_process(request->candidate_pid);
    if (process) {
        process->host = child->channel->host;
        process->execed = !request->image.fork_section;
    }
    ReleaseMutex(namespace_mutex);
    if (!process) goto failed;
    if (request->image.fork_section) {
        /* Publish the child and CLONE_PARENT_SETTID in the parent before
           the new worker can return to guest code. A dead parent leaves
           an orphan that still needs to start. */
        request->fork_ready = true;
        if (SetEvent(request->response)) {
            HANDLE published[] = {source->process, request->request};
            WaitForMultipleObjects(2, published, FALSE, INFINITE);
        }
        request->fork_ready = false;
    }
    child->next = *workers;
    *workers = child;
    request->result = 0;
    close_manifest_handles(request, false);
    SetEvent(child->channel->commit);
    SetEvent(request->response);
    return;

failed:
    if (child && child->process) {
        if (child->termination_wait) {
            UnregisterWaitEx(child->termination_wait, INVALID_HANDLE_VALUE);
            child->termination_wait = NULL;
        }
        terminate_worker(child->process);
        child->process = NULL;
    }
    if (child) close_worker(child);
    else {
        CloseHandle(request->candidate_done);
        CloseHandle(request->candidate_lifetime);
    }
    close_manifest_handles(request, false);
    request->result = error;
    SetEvent(request->response);
}

static unsigned child_status(const struct process_control *channel, DWORD result)
{
    if (channel->exit_signal) return channel->exit_signal & 127;
    if (result == 0xc0000005) return 11; /* access violation */
    if (result == 0xc000001d) return 4;  /* illegal instruction */
    if (result == 0xc0000094) return 8;  /* integer divide by zero */
    if (result == 0xc000013a) return 2;  /* console interrupt */
    return (result & 255) << 8;
}

static void terminate_killed_worker(struct native_worker *worker)
{
    if (worker->retired) return;
    struct process_control *channel = worker->channel;
    lock_namespace();
    const struct namespace_process *process = find_process(channel->pid);
    if (process && process->kill_requested && !__atomic_load_n(&channel->retired, __ATOMIC_ACQUIRE)) {
        if (worker_hosts_children(channel->host, channel->pid)) {
            begin_process_exit(channel, 0, LPR_LINUX_SIGKILL, true);
        } else if (TerminateProcess(worker->process, 128 + LPR_LINUX_SIGKILL) &&
                   WaitForSingleObject(worker->process, INFINITE) == WAIT_OBJECT_0) {
            channel->exit_signal = LPR_LINUX_SIGKILL;
        }
    }
    ReleaseMutex(namespace_mutex);
}

static void publish_logical_exit(struct native_worker *worker, DWORD *root_result, uint32_t root_pid)
{
    struct process_control *channel = worker->channel;
    if (worker->retired || WaitForSingleObject(channel->drained, 0) != WAIT_OBJECT_0 ||
        !channel->logical_exit) return;
    worker->retired = true;
    DWORD status = channel->exit_signal ? 128 + channel->exit_signal : channel->logical_status;
    if (channel->pid == root_pid) *root_result = status;
    finish_process(channel->pid, 0);
    if (worker->lifetime) {
        collect_times(worker);
        worker->lifetime->status = child_status(channel, status);
        if (worker->completion) {
            SetEvent(worker->completion);
            wake_parent(channel->pid);
        }
    }
}

static uint32_t supervise(int argc, wchar_t **argv)
{
    wchar_t launcher[MAX_PATH];
    DWORD length = GetModuleFileNameW(NULL, launcher, MAX_PATH);
    if (!length || length >= MAX_PATH) return 125;
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE,
                                        0, sizeof(*space), NULL);
    if (!section) return 125;
    space = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(*space));
    if (!space) return 125;
    space->next_pid = 2;
    HMODULE entropy = LoadLibraryA("advapi32.dll");
    typedef BOOLEAN (WINAPI *random_fn)(void *, ULONG);
    random_fn random = entropy ? (random_fn)GetProcAddress(entropy, "SystemFunction036") : NULL;
    if (!random || !random(&space->token, sizeof(space->token))) return 125;
    namespace_mutex = CreateMutexW(&inherit, FALSE, NULL);
    HANDLE wake = CreateEventW(&inherit, FALSE, FALSE, NULL);
    supervisor_wake = wake;
    HANDLE self = GetCurrentProcess(), supervisor;
    if (!namespace_mutex || !wake || !DuplicateHandle(self, self, self, &supervisor,
                                   SYNCHRONIZE | PROCESS_DUP_HANDLE, TRUE, 0)) return 125;
    uint32_t root_pid = 2;
    space->processes[0] = (struct namespace_process){
        .pid = root_pid, .ppid = 1, .group = root_pid, .session = root_pid, .execed = true,
    };
    space->process_count = 1;
    struct native_worker *workers = allocate_worker(root_pid, supervisor, section, wake);
    if (!workers) return 125;
    space->processes[0].host = workers->channel->host;
    if (!map_lifetime(root_pid, &workers->mailbox, &workers->lifetime_section, &workers->lifetime, true)) {
        close_worker(workers);
        return 125;
    }
    DWORD input_mode, output_mode = 0;
    space->console = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &input_mode) != 0;
    space->foreground = root_pid;
    if (space->console) {
        GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &output_mode);
        space->terminal = (struct win7_termios){
            .input = (input_mode & ENABLE_LINE_INPUT) ? WIN7_ICRNL : 0,
            .output = (output_mode & ENABLE_PROCESSED_OUTPUT) ? WIN7_OPOST | WIN7_ONLCR : 0,
            .control = 0x30, /* CS8 */
            .local = ((input_mode & ENABLE_PROCESSED_INPUT) ? WIN7_ISIG : 0) |
                     ((input_mode & ENABLE_LINE_INPUT) ? WIN7_ICANON : 0) |
                     ((input_mode & ENABLE_ECHO_INPUT) ? WIN7_ECHO | WIN7_ECHOE | WIN7_ECHOCTL : 0),
            .cc = {[WIN7_VINTR] = 3, [WIN7_VQUIT] = 28, [WIN7_VERASE] = 8, [WIN7_VKILL] = 21,
                   [WIN7_VEOF] = 4, [WIN7_VMIN] = 1, [WIN7_VSUSP] = 26},
        };
        console_readable = open_process_event(root_pid, L'k', true, false);
        console_settings_event = open_process_event(root_pid, L'o', true, false);
        console_output_mutex = open_console_output_mutex(root_pid, true);
        console_wake = wake;
        if (!console_readable || !console_settings_event || !console_output_mutex ||
            !SetConsoleCtrlHandler(console_control, TRUE) ||
            !win7_console_start(input_mode, console_settings_event)) {
            close_worker(workers);
            return 125;
        }
    }
    if (start_worker(launcher, argc, argv, workers, NULL, &workers->process)) {
        if (space->console) win7_console_stop();
        close_worker(workers);
        return 125;
    }
    if (!watch_worker(workers->process, wake, &workers->termination_wait)) {
        terminate_worker(workers->process);
        workers->process = NULL;
        if (space->console) win7_console_stop();
        close_worker(workers);
        return 125;
    }

    DWORD root_result = 125;
    while (workers) {
        WaitForSingleObject(wake, INFINITE);
        deliver_console_interrupt();
        for (struct native_worker **slot = &workers; *slot;) {
            struct native_worker *worker = *slot;
            struct process_control *channel = worker->channel;
            if (WaitForSingleObject(channel->request, 0) == WAIT_OBJECT_0) {
                if (channel->candidate_pid == channel->pid)
                    replace_worker(launcher, worker, &workers);
                else
                    promote_child(launcher, worker, &workers);
                /* Promotion can prepend a worker, so locate the source again. */
                while (*slot != worker) slot = &(*slot)->next;
            }
            terminate_killed_worker(worker);
            publish_logical_exit(worker, &root_result, root_pid);
            if (WaitForSingleObject(worker->process, 0) != WAIT_OBJECT_0) {
                slot = &worker->next;
                continue;
            }
            DWORD result = 125;
            GetExitCodeProcess(worker->process, &result);
            if (!worker->retired && channel->pid == root_pid) root_result = result;
            lock_namespace();
            retire_worker_futexes(GetProcessId(worker->process));
            ReleaseMutex(namespace_mutex);
            finish_process(worker->retired ? 0 : channel->pid, channel->host);
            if (worker->lifetime && !worker->retired) {
                collect_times(worker);
                worker->lifetime->status = child_status(channel, result);
                if (worker->completion) {
                    SetEvent(worker->completion);
                    wake_parent(channel->pid);
                }
            }
            *slot = worker->next;
            close_worker(worker);
        }
    }
    if (space->console) win7_console_stop();
    return root_result;
}

bool win7_process_bootstrap(int *argc, wchar_t ***argv, uint32_t *exit_code)
{
    replacement = *argc >= 2 && lstrcmpW((*argv)[1], replacement_option) == 0;
    if (!replacement && (*argc < 2 || lstrcmpW((*argv)[1], worker_option) != 0)) {
        *exit_code = supervise(*argc, *argv);
        return false;
    }
    *exit_code = 125;
    if (*argc < 3) return false;
    HANDLE bootstrap = handle_from_hex((*argv)[2]);
    if (!bootstrap || bootstrap == INVALID_HANDLE_VALUE) return false;
    control = MapViewOfFile(bootstrap, FILE_MAP_WRITE, 0, 0, sizeof(*control));
    CloseHandle(bootstrap);
    if (!control) return false;
    if (!control->pid) return false;
    namespace_mutex = control->namespace_mutex;
    space = MapViewOfFile(control->namespace_section, FILE_MAP_WRITE, 0, 0, sizeof(*space));
    if (!space) return false;
    if (!map_lifetime(control->pid, &initial_mailbox, &initial_lifetime_section, &initial_lifetime, false))
        return false;
    initial_process.pid = control->pid;
    if (space->console) {
        console_readable = open_process_event(2, L'k', false, false);
        console_settings_event = open_process_event(2, L'o', false, false);
        console_output_mutex = open_console_output_mutex(2, false);
        if (!console_readable || !console_settings_event || !console_output_mutex ||
            !SetConsoleCtrlHandler(console_control, TRUE))
            return false;
    }
    (*argv)[2] = (*argv)[0];
    *argv += 2;
    *argc -= 2;
    return true;
}

const struct win7_exec_image *win7_process_replacement(void)
{
    return replacement ? &control->image : NULL;
}

int win7_process_import_children(const struct win7_exec_image *image)
{
    if (!image->child_count) return 0;
    HANDLE section = image->child_records;
    const struct inherited_child *records = MapViewOfFile(section, FILE_MAP_READ, 0, 0,
                                                           image->child_count * sizeof(*records));
    CloseHandle(section);
    if (!records) return -5;
    int status = 0;
    for (unsigned i = 0; i < image->child_count; ++i) {
        const struct inherited_child *source = &records[i];
        struct win7_child *child = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*child));
        if (!child) {
            status = -12;
            break;
        }
        child->refs = 1;
        child->creator = initial_process.pid;
        child->process = (struct win7_guest_process){.pid = source->pid, .record = child};
        child->lifetime_section = source->section;
        child->changed = source->done;
        child->promoted = true;
        child->lifetime = MapViewOfFile(child->lifetime_section, FILE_MAP_WRITE, 0, 0,
                                       sizeof(*child->lifetime));
        if (!child->lifetime || !open_mailbox(source->pid, &child->mailbox, false)) {
            release_child(child);
            status = -12;
            break;
        }
        child->notified = source->notified;
        child->next = initial_process.children;
        initial_process.children = child;
        __atomic_fetch_add(&initial_process.child_count, 1, __ATOMIC_RELEASE);
    }
    UnmapViewOfFile(records);
    return status;
}

void win7_process_ready(void)
{
    if (!replacement) return;
    control->candidate_status = 0;
    SetEvent(control->ready);
    HANDLE waiting[] = {control->commit, control->supervisor};
    if (WaitForMultipleObjects(2, waiting, FALSE, INFINITE) != WAIT_OBJECT_0) ExitProcess(125);
    replacement = false;
}

void win7_process_startup_error(int status)
{
    if (!replacement) return;
    control->candidate_status = status;
    SetEvent(control->ready);
    /* The supervisor reads the error before dropping the candidate. */
    WaitForSingleObject(control->supervisor, INFINITE);
    ExitProcess(125);
}

static int copy_string(char *out, unsigned capacity, const char *source, unsigned *size)
{
    uintptr_t address = (uintptr_t)source;
    unsigned done = 0;
    while (done < capacity) {
        unsigned chunk = 4096 - (address & 4095);
        if (chunk > capacity - done) chunk = capacity - done;
        if (!win7_guest_memory((const void *)address, chunk, false)) return -14;
        const char *bytes = (const void *)address;
        for (unsigned i = 0; i < chunk; ++i) {
            out[done++] = bytes[i];
            if (!out[done - 1]) {
                *size = done;
                return 0;
            }
        }
        address += chunk;
    }
    return -7;
}

static int copy_arguments(struct win7_exec_image *image, const char *const *list, uint32_t *count)
{
    if (!list) return 0;
    for (unsigned i = 0;; ++i) {
        if (!win7_guest_memory(list + i, sizeof(*list), false)) return -14;
        const char *arg = list[i];
        if (!arg) return 0;
        unsigned after = (image->argc + image->envc + 1) * sizeof(uintptr_t);
        if (after >= WIN7_EXEC_ARGUMENT_BYTES - image->used) return -7;
        unsigned remaining = WIN7_EXEC_ARGUMENT_BYTES - image->used - after;
        if (remaining > 32 * 4096) remaining = 32 * 4096;
        unsigned bytes;
        int status = copy_string(image->strings + image->used, remaining, arg, &bytes);
        if (status) return status;
        image->used += bytes;
        ++*count;
    }
}

/* Called with the child list locked through the exec commit, so a thread
   in the old image cannot reap a child after this snapshot. */
static int export_children(const struct win7_guest_process *process, struct win7_exec_image *image)
{
    unsigned count = 0;
    for (struct win7_child *child = process->children; child; child = child->next) ++count;
    if (!count) return 0;
    uint64_t bytes = (uint64_t)count * sizeof(struct inherited_child);
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                        (DWORD)(bytes >> 32), (DWORD)bytes, NULL);
    if (!section) return -12;
    struct inherited_child *records = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, (size_t)bytes);
    if (!records) {
        CloseHandle(section);
        return -12;
    }
    HANDLE self = GetCurrentProcess(), supervisor = control->supervisor;
    unsigned i = 0;
    int result = 0;
    for (struct win7_child *child = process->children; child; child = child->next, ++i) {
        records[i].pid = child->process.pid;
        records[i].notified = child->notified;
        if (!DuplicateHandle(self, child->lifetime_section, supervisor, &records[i].section,
                             FILE_MAP_WRITE, TRUE, 0) ||
            !DuplicateHandle(self, child->changed, supervisor, &records[i].done,
                             SYNCHRONIZE, TRUE, 0)) {
            result = -5;
            break;
        }
    }
    if (!result && !DuplicateHandle(self, section, supervisor, &image->child_records,
                                     FILE_MAP_READ, TRUE, 0)) result = -5;
    if (result) {
        for (unsigned j = 0; j < count; ++j) {
            if (records[j].section)
                DuplicateHandle(supervisor, records[j].section, NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
            if (records[j].done)
                DuplicateHandle(supervisor, records[j].done, NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
        }
    } else image->child_count = count;
    UnmapViewOfFile(records);
    CloseHandle(section);
    return result;
}

static void publish_fork(struct win7_child *child, uint32_t *parent_tid)
{
    if (parent_tid) {
        win7_lock_guest_memory();
        if (win7_guest_memory(parent_tid, sizeof(*parent_tid), true))
            __atomic_store_n(parent_tid, child->process.pid, __ATOMIC_RELEASE);
        win7_unlock_guest_memory();
    }
    struct win7_guest_process *parent = win7_current_process();
    AcquireSRWLockExclusive(&children_lock);
    retain_child(child);
    child->next = parent->children;
    parent->children = child;
    __atomic_fetch_add(&parent->child_count, 1, __ATOMIC_RELEASE);
    win7_signal_wake_waiters();
    ReleaseSRWLockExclusive(&children_lock);
}

/* Both exec and fork use the supervisor to start a Windows worker. */
static int submit_worker(struct win7_file *const *sockets, struct win7_child *child, uint32_t *parent_tid)
{
    control->socket_target = 0;
    control->socket_result = 0;
    control->fork_ready = false;
    HANDLE waiting[] = {control->response, control->supervisor};
    if (!SetEvent(control->request) || !SetEvent(control->wake)) return -5;
    while (WaitForMultipleObjects(2, waiting, FALSE, INFINITE) == WAIT_OBJECT_0) {
        DWORD target = control->socket_target;
        if (target) control->socket_result = win7_vfs_export_sockets(&control->image, sockets, target);
        else if (control->fork_ready && child) publish_fork(child, parent_tid);
        else return control->result;
        if (!SetEvent(control->request)) return -5;
    }
    return -5;
}

int64_t win7_process_exec(const char *path, const char *const *argv, const char *const *envp,
                          bool profile, bool veh_only)
{
    AcquireSRWLockExclusive(&worker_lock);
    if (win7_process_image_retired()) {
        ReleaseSRWLockExclusive(&worker_lock);
        win7_exit_current(0);
    }
    struct win7_file *sockets[WIN7_FD_COUNT] = {0};
    struct win7_exec_image *image = &control->image;
    __builtin_memset(image, 0, offsetof(struct win7_exec_image, strings));
    unsigned path_bytes;
    int result = copy_string(image->execfn, sizeof(image->execfn), path, &path_bytes);
    if (result == -7) result = -36;
    if (!result) result = copy_arguments(image, argv, &image->argc);
    if (!result && !image->argc) {
        __builtin_memcpy(image->strings, image->execfn, path_bytes);
        image->argc = 1;
        image->used = path_bytes;
    }
    if (!result) result = copy_arguments(image, envp, &image->envc);
    if (!result) result = win7_vfs_prepare_exec(image->execfn, control->supervisor, image, sockets);
    struct win7_guest_process *process = win7_current_process();
    struct win7_child *child = process->record;
    control->candidate_done = NULL;
    control->candidate_lifetime = NULL;
    HANDLE self = GetCurrentProcess();
    if (!result && child) {
        if (!DuplicateHandle(self, child->lifetime_section, control->supervisor,
                             &control->candidate_lifetime, FILE_MAP_WRITE, FALSE, 0) ||
            !DuplicateHandle(self, child->changed, control->supervisor,
                             &control->candidate_done, EVENT_MODIFY_STATE, FALSE, 0)) result = -5;
    }
    AcquireSRWLockExclusive(&children_lock);
    if (!result) result = export_children(process, image);
    if (result) {
        if (control->candidate_lifetime)
            DuplicateHandle(control->supervisor, control->candidate_lifetime, NULL, NULL, 0,
                            FALSE, DUPLICATE_CLOSE_SOURCE);
        if (control->candidate_done)
            DuplicateHandle(control->supervisor, control->candidate_done, NULL, NULL, 0,
                            FALSE, DUPLICATE_CLOSE_SOURCE);
        close_manifest_handles(control, true);
    } else {
        image->profile = profile;
        image->veh_only = veh_only;
        control->candidate_pid = process->pid;
        if (child) {
            FILETIME created, ended;
            GetThreadTimes(GetCurrentThread(), &created, &ended, &child->lifetime->kernel_time,
                           &child->lifetime->user_time);
        }
        win7_signals_export_exec(image);
        result = submit_worker(sockets, NULL, NULL);
        if (!result && child) {
            win7_vfs_release_exec_sockets(sockets);
            child->promoted = true;
            while (process->children) unlink_child(process, process->children);
            ReleaseSRWLockExclusive(&children_lock);
            ReleaseSRWLockExclusive(&worker_lock);
            win7_exit_current(0);
        }
    }
    win7_vfs_release_exec_sockets(sockets);
    ReleaseSRWLockExclusive(&children_lock);
    ReleaseSRWLockExclusive(&worker_lock);
    if (win7_process_image_retired()) win7_exit_current(0);
    return result;
}

int64_t win7_process_fork(struct win7_syscall_frame *frame, const struct win7_fork_tids *tids,
                          bool profile, bool veh_only)
{
    if (tids && tids->parent_set && !win7_guest_memory(tids->parent_set, sizeof(uint32_t), true))
        return -14;
    struct win7_guest_process *parent = win7_current_process();
    uint32_t pid = win7_alloc_linux_id();
    if (!pid) return -11;
    struct win7_child *child = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*child));
    if (!child) return -12;
    child->refs = 1;
    child->creator = win7_guest_tid();
    child->process.pid = pid;
    child->promoted = true;
    child->changed = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!child->changed || !map_lifetime(pid, &child->mailbox, &child->lifetime_section,
                                        &child->lifetime, true)) {
        release_child(child);
        return -12;
    }

    AcquireSRWLockExclusive(&worker_lock);
    if (win7_process_image_retired()) {
        ReleaseSRWLockExclusive(&worker_lock);
        release_child(child);
        win7_exit_current(0);
    }
    struct win7_exec_image *image = &control->image;
    struct win7_file *sockets[WIN7_FD_COUNT] = {0};
    __builtin_memset(image, 0, offsetof(struct win7_exec_image, strings));
    image->profile = profile;
    image->veh_only = veh_only;
    if (tids) {
        image->fork_set_tid = (uintptr_t)tids->child_set;
        image->fork_clear_tid = (uintptr_t)tids->child_clear;
    }
    control->candidate_lifetime = NULL;
    control->candidate_done = NULL;
    win7_lock_guest_memory();
    int result = win7_fork_snapshot(frame, control->supervisor, image);
    if (!result) result = win7_vfs_prepare_fork(control->supervisor, image, sockets);
    win7_unlock_guest_memory();
    HANDLE self = GetCurrentProcess();
    if (!result && (!DuplicateHandle(self, child->lifetime_section, control->supervisor,
                                     &control->candidate_lifetime, FILE_MAP_WRITE, FALSE, 0) ||
                    !DuplicateHandle(self, child->changed, control->supervisor,
                                     &control->candidate_done, EVENT_MODIFY_STATE, FALSE, 0))) result = -5;
    if (!result && !register_child(pid, parent->pid)) result = -11;
    if (result) {
        if (control->candidate_lifetime)
            DuplicateHandle(control->supervisor, control->candidate_lifetime, NULL, NULL, 0,
                            FALSE, DUPLICATE_CLOSE_SOURCE);
        if (control->candidate_done)
            DuplicateHandle(control->supervisor, control->candidate_done, NULL, NULL, 0,
                            FALSE, DUPLICATE_CLOSE_SOURCE);
        close_manifest_handles(control, true);
    } else {
        control->candidate_pid = pid;
        /* The submit path gives the parent table its own reference. */
        result = submit_worker(sockets, child, tids ? tids->parent_set : NULL);
        if (result) forget_process(pid);
    }
    win7_vfs_release_exec_sockets(sockets);
    ReleaseSRWLockExclusive(&worker_lock);
    release_child(child);
    return result ? result : (int64_t)pid;
}
