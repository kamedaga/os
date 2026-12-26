#define _GNU_SOURCE
#include "seccomp.h"
#include "../runtime/lpr_seccomp_bpf.h"
#include "../../../lpr_supervisor/include/lpr_supervisor/capabilities.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>

enum { DISABLED, STRICT, FILTER };
enum { SET_STRICT, SET_FILTER, GET_ACTION_AVAIL };
enum { TSYNC = 1, LOG = 2, SPEC_ALLOW = 4, TSYNC_ESRCH = 16 };

/* runtime_lock の下でのみ更新する。各スレッドと直後のフィルターが
 * それぞれ一つ参照を持つ。公開後は命令列と親を変更しない。 */
struct filter {
    struct filter *parent;
    unsigned refs, count, total, len;
    bool log;
    struct lpr_seccomp_insn program[];
};

struct seccomp_state {
    struct seccomp_state *next;
    struct filter *head;
    int tid;
    bool strict, need_nnp;
};

bool seccomp_active;
static struct seccomp_state leader;
static struct seccomp_state *threads = &leader;
static _Thread_local struct seccomp_state *worker;

static struct seccomp_state *self(void)
{
    return worker ? worker : &leader;
}

static void release(struct filter *f)
{
    while (f && !--f->refs) {
        struct filter *parent = f->parent;
        free(f);
        f = parent;
    }
}

struct seccomp_state *seccomp_clone(int tid)
{
    struct seccomp_state *child = malloc(sizeof *child);
    if (!child) return NULL;
    *child = *self();
    child->tid = tid;
    if (child->head) ++child->head->refs;
    child->next = threads;
    threads = child;
    return child;
}

void seccomp_enter_thread(struct seccomp_state *state)
{
    worker = state;
}

void seccomp_drop(struct seccomp_state *state)
{
    if (!state) state = self();
    struct seccomp_state **p = &threads;
    while (*p != state) p = &(*p)->next;
    *p = state->next;
    release(state->head);
    if (state != &leader) free(state);
}

void seccomp_after_fork(void)
{
    struct seccomp_state keep = *self();
    if (keep.head) ++keep.head->refs;
    while (threads) seccomp_drop(threads);
    worker = NULL;
    leader = keep;
    leader.tid = 0;
    leader.next = NULL;
    threads = &leader;
    seccomp_active = leader.strict || leader.head;
}

static int state_tid(const struct seccomp_state *s)
{
    return s->tid ? s->tid : process_id();
}

bool seccomp_status(int tid, unsigned *mode, unsigned *count)
{
    for (struct seccomp_state *s = threads; s; s = s->next) {
        if (state_tid(s) != tid) continue;
        *mode = s->strict ? STRICT : s->head ? FILTER : DISABLED;
        *count = s->head ? s->head->count : 0;
        return true;
    }
    return false;
}

static void activate(void)
{
    if (seccomp_enabled()) return;
    /* 鍵と syscall の転送だけでは、ゲストの命令列と全ポインタの安全性は保証できない。 */
    fputs(linux_pku ?
          "LPR: warning: seccomp uses PKU and syscall interception; not a security boundary\n" :
          "LPR: warning: seccomp filters Linux syscalls without PKU isolation; not a security boundary\n",
          stderr);
    __atomic_store_n(&seccomp_active, true, __ATOMIC_RELEASE);
}

static int attach(const void *code, unsigned len, unsigned flags)
{
    struct seccomp_state *caller = self();
    struct filter *parent = caller->head;
    if (!len || len > LPR_SECCOMP_MAX_INSNS || caller->strict) return -EINVAL;
    if (parent && !lpr_seccomp_chain_fits(len, parent->total, parent->count))
        return -ENOMEM;
    size_t bytes = len * sizeof(struct lpr_seccomp_insn);
    struct filter *f = malloc(sizeof *f + bytes);
    if (!f) return -ENOMEM;
    *f = (struct filter){.parent = parent, .refs = 1, .log = flags & LOG, .len = len,
                         .count = 1 + (parent ? parent->count : 0),
                         .total = len + (parent ? parent->total : 0)};
    memcpy(f->program, code, bytes);
    int error = lpr_seccomp_bpf_check(f->program, len);
    if (error) {
        free(f);
        return error;
    }

    if (flags & TSYNC) {
        /* 競合をすべて調べてから公開する。作成中の子もリストに含む。 */
        for (struct seccomp_state *s = threads; s; s = s->next) {
            struct filter *ancestor = parent;
            while (ancestor && ancestor != s->head) ancestor = ancestor->parent;
            if (s->strict || ancestor != s->head) {
                free(f);
                return flags & TSYNC_ESRCH ? -ESRCH : state_tid(s);
            }
        }
        for (struct seccomp_state *s = threads; s; s = s->next) {
            if (s == caller) continue;
            ++f->refs;
            release(s->head);
            s->head = f;
            s->need_nnp |= current_credentials()->caps.no_new_privs;
        }
    }
    caller->head = f;
    activate();
    return 0;
}

static int available(const void *arg)
{
    uint32_t action;
    if (!guest_accessible(arg, sizeof action, PACHA_VM_READ)) return -EFAULT;
    memcpy(&action, arg, sizeof action);
    switch (action) {
    case LPR_SECCOMP_RET_KILL_PROCESS: case LPR_SECCOMP_RET_KILL_THREAD:
    case LPR_SECCOMP_RET_TRAP: case LPR_SECCOMP_RET_ERRNO:
    case LPR_SECCOMP_RET_TRACE: case LPR_SECCOMP_RET_LOG: case LPR_SECCOMP_RET_ALLOW:
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}

long seccomp_call(unsigned op, unsigned flags, const void *arg)
{
    if (op == GET_ACTION_AVAIL) return flags ? -EINVAL : available(arg);
    if (op == SET_STRICT) {
        if (flags || arg || self()->head) return -EINVAL;
        self()->strict = true;
        activate();
        return 0;
    }
    if (op != SET_FILTER || flags & ~(TSYNC | LOG | SPEC_ALLOW | TSYNC_ESRCH))
        return -EINVAL;

    struct { uint16_t len; const void *code; } prog;
    if (!guest_accessible(arg, sizeof prog, PACHA_VM_READ)) return -EFAULT;
    memcpy(&prog, arg, sizeof prog);
    if (!prog.len || prog.len > LPR_SECCOMP_MAX_INSNS) return -EINVAL;
    const struct linux_caps *caps = &current_credentials()->caps;
    if (!caps->no_new_privs && !(caps->effective & (1ull << LC_SYS_ADMIN))) return -EACCES;
    if (!prog.code) return -EINVAL;
    if (!guest_accessible(prog.code, prog.len * sizeof(struct lpr_seccomp_insn), PACHA_VM_READ))
        return -EFAULT;
    return attach(prog.code, prog.len, flags);
}

unsigned seccomp_mode(void)
{
    struct seccomp_state *s = self();
    return s->strict ? STRICT : s->head ? FILTER : DISABLED;
}

long seccomp_prctl(unsigned mode, const void *arg)
{
    if (mode == STRICT) return seccomp_call(SET_STRICT, 0, NULL);
    if (mode == FILTER) return seccomp_call(SET_FILTER, 0, arg);
    return -EINVAL;
}

long seccomp_filter(registers *r)
{
    struct seccomp_state *s = self();
    if (s->strict && r->rax != SYS_read && r->rax != SYS_write &&
        r->rax != SYS_exit && r->rax != SYS_rt_sigreturn)
        seccomp_kill_thread(SIGKILL);
    if (!s->head) return dispatch(r);

    /* 資格情報の更新はそのスレッドの Supervisor 端点から行う。 */
    if (s->need_nnp) {
        registers set = {.rax = SYS_prctl, .rdi = PR_SET_NO_NEW_PRIVS, .rsi = 1};
        if (!current_credentials()->caps.no_new_privs && credential_call(&set))
            _Exit(-SIGSYS);
        s->need_nnp = false;
    }
    struct lpr_seccomp_data data = {
        .nr = r->rax, .arch = LPR_SECCOMP_AUDIT_ARCH_X86_64, .instruction_pointer = r->rip,
        .args = {r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9},
    };
    uint32_t result = LPR_SECCOMP_RET_ALLOW;
    bool log = false;
    for (struct filter *f = s->head; f; f = f->parent) {
        uint32_t next = lpr_seccomp_select(result, lpr_seccomp_bpf_run(f->program, f->len, &data));
        if (next != result) log = f->log;
        result = next;
    }
    unsigned action = result & LPR_SECCOMP_RET_ACTION_FULL;
    unsigned value = result & LPR_SECCOMP_RET_DATA;
    if (action == LPR_SECCOMP_RET_LOG || (log && action != LPR_SECCOMP_RET_ALLOW))
        fprintf(stderr, "LPR: seccomp syscall=%d action=%#x\n", data.nr, action);
    switch (action) {
    case LPR_SECCOMP_RET_ALLOW: case LPR_SECCOMP_RET_LOG:
        return dispatch(r);
    case LPR_SECCOMP_RET_ERRNO:
        return -(long)(value > 4095 ? 4095 : value);
    case LPR_SECCOMP_RET_TRACE: case LPR_SECCOMP_RET_USER_NOTIF:
        return -ENOSYS;
    case LPR_SECCOMP_RET_TRAP:
        seccomp_trap(r, value);
        return r->rax;
    case LPR_SECCOMP_RET_KILL_THREAD:
        seccomp_kill_thread(SIGSYS);
    default:
        _Exit(-SIGSYS);
    }
}

/* Task 交換時だけ、argv/env の直後に古い順で格納する。strict では
 * execve 自体が許可されない。継承 FD は同じ領域の末尾から詰める。 */
struct saved_filter {
    uint32_t len, flags;
};

int seccomp_pack(struct lprs_arguments *args, size_t *used)
{
    struct filter *head = self()->head;
    args->seccomp_bytes = 0;
    if (!head) return 0;
    size_t bytes = head->count * sizeof(struct saved_filter) +
                   head->total * sizeof(struct lpr_seccomp_insn);
    if (bytes > sizeof args->strings - *used) return -E2BIG;
    args->seccomp_bytes = bytes;
    *used += bytes;
    char *end = args->strings + *used;
    for (struct filter *f = head; f; f = f->parent) {
        struct saved_filter record = {f->len, f->log ? LOG : 0};
        size_t size = f->len * sizeof *f->program;
        end -= size;
        memcpy(end, f->program, size);
        end -= sizeof record;
        memcpy(end, &record, sizeof record);
    }
    return 0;
}

int seccomp_restore(const char *src, size_t bytes)
{
    while (bytes) {
        struct saved_filter record;
        if (bytes < sizeof record) return -EINVAL;
        memcpy(&record, src, sizeof record);
        src += sizeof record;
        bytes -= sizeof record;
        size_t size = record.len * sizeof(struct lpr_seccomp_insn);
        if (size > bytes || record.flags & ~LOG) return -EINVAL;
        int rc = attach(src, record.len, record.flags);
        if (rc) return rc;
        src += size;
        bytes -= size;
    }
    return 0;
}
