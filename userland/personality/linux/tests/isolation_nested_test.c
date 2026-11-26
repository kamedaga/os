/* lpr_isolation_admit / lpr_isolation_dispatch_nested (ISOLATION.md "Guest
 * pointers"), on the host: heap buffers stand for guest memory, addresses at
 * or above LPR_ISOLATION_GUEST_END for runtime memory. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../runtime/lpr_isolation.h"

#define RUNTIME 0x00007e0000001000ull
#define EFAULT 14
#define EINVAL 22
#define EMSGSIZE 90

void *lpr_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void lpr_state_lock(void) {}
void lpr_state_unlock(void) {}
int lpr_patch_scan_wrpkru(uint8_t *b, uint64_t n, uint64_t *r) { (void)b; (void)n; *r = 0; return 0; }
static unsigned maps, unmaps;
int64_t lpr_pacha_syscall6(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)nr; (void)a0; (void)a1; (void)a3; (void)a4; (void)a5;
    ++maps;
    return (int64_t)(uintptr_t)aligned_alloc(4096, a2);
}
int64_t lpr_pacha_syscall2(uint64_t nr, uint64_t a0, uint64_t a1)
{
    (void)nr; (void)a1;
    ++unmaps;
    free((void *)(uintptr_t)a0);
    return 0;
}

struct iov { uint64_t base, len; };
struct msg { uint64_t name; uint32_t namelen, pad0; uint64_t iov, iovlen, control, controllen; uint32_t flags, pad1; };
struct mmsg { struct msg hdr; uint32_t len, pad0; };

static unsigned calls;
static uint64_t seen[6];
/* Snapshots of what the handler received, taken while the copy is live. */
static struct iov seen_iov[2];
static struct msg seen_msg;
static int64_t answer;
static int64_t record(void *frame, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)frame; (void)nr;
    ++calls;
    const uint64_t a[6] = { a0, a1, a2, a3, a4, a5 };
    memcpy(seen, a, sizeof(a));
    if (nr == 19 || nr == 20) memcpy(seen_iov, (void *)(uintptr_t)a1, sizeof(seen_iov));
    if (nr == 46 || nr == 47) {
        memcpy(&seen_msg, (void *)(uintptr_t)a1, sizeof(seen_msg));
        if (seen_msg.iovlen >= 2) memcpy(seen_iov, (void *)(uintptr_t)seen_msg.iov, sizeof(seen_iov));
    }
    if (nr == 47) { /* recvmsg: the handler writes its outputs into the copy */
        struct msg *m = (void *)(uintptr_t)a1;
        m->namelen = 7; m->controllen = 3; m->flags = 0x40;
    }
    if (nr == 299 || nr == 307) {
        struct mmsg *v = (void *)(uintptr_t)a1;
        for (uint64_t i = 0; i < a2; ++i) { v[i].len = (uint32_t)(100 + i); v[i].hdr.flags = 5; }
        return answer ? answer : (int64_t)a2;
    }
    return answer;
}

static int64_t run(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    const uint64_t args[6] = { a0, a1, a2, a3, 0, 0 };
    const int64_t refused = lpr_isolation_admit(nr, args);
    if (refused) return refused;
    int64_t result = 0;
    calls = 0;
    if (!lpr_isolation_dispatch_nested(NULL, nr, args, record, &result))
        result = record(NULL, nr, a0, a1, a2, a3, 0, 0);
    return result;
}

#define G(p) ((uint64_t)(uintptr_t)(p))
int main(void)
{
    char *buffer = malloc(64);
    struct iov *vec = malloc(4 * sizeof(*vec));
    /* Top-level pointers. */
    assert(run(0, 0, RUNTIME, 8, 0) == -EFAULT);              /* read */
    assert(run(0, 0, G(buffer), 8, 0) == 0 && calls == 1);
    assert(run(257, 0, RUNTIME, 0, 0) == -EFAULT);            /* openat path */
    assert(run(16, 0, 0x5401, RUNTIME, 0) == -EFAULT);        /* ioctl arg */
    assert(run(202, G(buffer), 0, 1, RUNTIME) == -EFAULT);    /* futex wait timeout */
    assert(run(202, G(buffer), 1, 1, RUNTIME) == 0);          /* futex wake: value */
    assert(run(56, 0x00100000, G(buffer), RUNTIME, 0) == -EFAULT); /* clone parent tid */
    assert(run(56, 0, G(buffer), RUNTIME, 0) == 0);           /* not a pointer then */
    /* readv: the handler sees a runtime copy whose bases were checked. */
    vec[0] = (struct iov){ G(buffer), 32 };
    vec[1] = (struct iov){ G(buffer) + 32, 32 };
    answer = 64;
    assert(run(19, 3, G(vec), 2, 0) == 64 && calls == 1 && seen[1] != G(vec));
    assert(!memcmp(seen_iov, vec, 2 * sizeof(*vec)));
    vec[1].base = RUNTIME;
    assert(run(20, 3, G(vec), 2, 0) == -EFAULT && calls == 0);
    vec[1] = (struct iov){ G(buffer), 0x00007e0000000000ull };
    assert(run(20, 3, G(vec), 2, 0) == -EFAULT && calls == 0); /* reaches the guard */
    vec[1] = (struct iov){ RUNTIME, 0 };
    assert(run(20, 3, G(vec), 2, 0) == 64);                   /* empty: never accessed */
    assert(run(19, 3, G(vec), 1025, 0) == -EINVAL);
    /* sendmsg / recvmsg. */
    struct msg *m = calloc(1, sizeof(*m));
    vec[1] = (struct iov){ G(buffer), 8 };
    *m = (struct msg){ .name = G(buffer), .namelen = 16, .iov = G(vec), .iovlen = 2,
        .control = G(buffer) + 16, .controllen = 32 };
    answer = 5;
    assert(run(47, 3, G(m), 0, 0) == 5 && calls == 1 && seen[1] != G(m));
    assert(m->namelen == 7 && m->controllen == 3 && m->flags == 0x40 && m->iov == G(vec));
    assert(seen_msg.iov != G(vec) && !memcmp(seen_iov, vec, 2 * sizeof(*vec)));
    m->namelen = 16; m->controllen = 32; m->flags = 0;
    assert(run(46, 3, G(m), 0, 0) == 5 && m->namelen == 16 && m->controllen == 32 && !m->flags);
    m->control = RUNTIME;
    assert(run(46, 3, G(m), 0, 0) == -EFAULT && calls == 0);
    m->control = 0;
    assert(run(46, 3, G(m), 0, 0) == -EFAULT);                /* length without buffer */
    m->controllen = 0; m->name = RUNTIME;
    assert(run(47, 3, G(m), 0, 0) == -EFAULT);
    m->name = 0; m->iovlen = 1025;
    assert(run(46, 3, G(m), 0, 0) == -EMSGSIZE);
    m->iovlen = 1; m->iov = RUNTIME;
    assert(run(46, 3, G(m), 0, 0) == -EFAULT);
    answer = -11;
    m->iov = G(vec); m->namelen = 16;
    assert(run(47, 3, G(m), 0, 0) == -11 && m->namelen == 16); /* no write-back on failure */
    /* sendmmsg / recvmmsg: messages before a bad one are handled. */
    struct mmsg *v = calloc(4, sizeof(*v));
    for (int i = 0; i < 4; ++i) v[i].hdr = (struct msg){ .iov = G(vec), .iovlen = 2 };
    answer = 0;
    assert(run(299, 3, G(v), 4, 0) == 4 && calls == 1 && maps == 0);
    for (int i = 0; i < 4; ++i) assert(v[i].len == 100u + (unsigned)i && v[i].hdr.flags == 5);
    memset(v, 0, 4 * sizeof(*v));
    for (int i = 0; i < 4; ++i) v[i].hdr = (struct msg){ .iov = G(vec), .iovlen = 2 };
    v[2].hdr.iov = RUNTIME;
    assert(run(307, 3, G(v), 4, 0) == 2 && seen[2] == 2);
    assert(v[0].len == 100 && v[1].len == 101 && !v[2].len && !v[0].hdr.flags);
    v[0].hdr.iov = RUNTIME;
    calls = 0;
    assert(run(307, 3, G(v), 4, 0) == -EFAULT && calls == 0);
    assert(run(307, 3, G(v), 1025, 0) == -EINVAL);
    assert(run(307, 3, RUNTIME, 1, 0) == -EFAULT);
    /* A large vector set uses a runtime mapping, released afterwards. */
    struct iov *many = calloc(1024, sizeof(*many));
    for (int i = 0; i < 1024; ++i) many[i] = (struct iov){ G(buffer), 1 };
    for (int i = 0; i < 4; ++i) v[i].hdr = (struct msg){ .iov = G(many), .iovlen = 1024 };
    assert(run(299, 3, G(v), 4, 0) == 4 && maps == 1 && unmaps == 1);
    puts("lpr isolation nested pointers PASS");
    return 0;
}
