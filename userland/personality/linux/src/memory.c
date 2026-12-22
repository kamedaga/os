#define _GNU_SOURCE
#include "virtual.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/shm.h>

/* exec時にLPRのヒープやFileDの窓を残し、Linuxが確保した範囲だけを外す。
 * 部分解除後に同じ番地をnative libcが再利用しても撤去しない。 */
/* shmat 一回分の参照を分割後の全区間で共有する。shmdt は元の
 * アドレスで識別し、穴に作り直された別の写像は残す。 */
struct attachment {
    uintptr_t base;
    unsigned pieces;
    int id;
};

struct area {
    uintptr_t start, end;
    struct area *next;
    struct attachment *shm;
    int anonymous_private;
};
static struct area *areas;

static int contains(uintptr_t start, uintptr_t end)
{
    for (struct area *a = areas; a && start < end; a = a->next) {
        if (a->start > start) return 0;
        if (a->end > start) start = a->end;
    }
    return start >= end;
}

/* 区間が二つに分かれる可能性は一回だけ。変更前にその分の領域を確保する。 */
static void remove_range(uintptr_t start, uintptr_t end, struct area *spare)
{
    unlock_pages(start, end);
    discard_sites(start, end);
    struct area **link = &areas;
    while (*link && (*link)->start < end) {
        struct area *a = *link;
        if (a->end <= start) {
            link = &a->next;
        } else if (a->start < start) {
            if (a->end > end) {
                *spare = *a;
                spare->start = end;
                if (a->shm) ++a->shm->pieces;
                a->next = spare;
                spare = NULL;
            }
            a->end = start;
            link = &a->next;
        } else if (a->end > end) {
            a->start = end;
        } else {
            *link = a->next;
            if (a->shm && !--a->shm->pieces) {
                shm_release(a->shm->id);
                free(a->shm);
            }
            free(a);
        }
    }
    free(spare);
}

/* 動的リンカーはDSO全体を予約した後にPT_LOADごとに上書きする。
 * 命令検査の失敗で予約済みの内容を壊さないよう、読み込みは別の窓で行う。 */
static long load_segment(long addr, size_t length, int prot, int flags, int fd, long offset,
                         struct sites **sites)
{
    if (offset < 0 || offset % 4096 || length > (size_t)(INT64_MAX - offset) ||
        (prot & PROT_EXEC && prot & PROT_WRITE)) return -EINVAL;
    unsigned char *copy = mmap(NULL, length, PROT_READ | PROT_WRITE,
                               MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (copy == MAP_FAILED) return -errno;
    long rc = 0;
    size_t used = 0;
    while (used < length) {
        long n = __pachaos_native_syscall(SYS_pread64, fd, (long)(copy + used),
                                          length - used, offset + used, 0, 0);
        if (n < 0) {
            rc = n;
            goto done;
        }
        if (!n) break;
        used += n;
    }
    if (prot & PROT_EXEC) {
        rc = patch_code(copy, used, fd, offset, sites);
        if (rc) goto done;
    }
    rc = __pachaos_native_syscall(SYS_mmap, addr, length, PROT_READ | PROT_WRITE,
                                 MAP_ANONYMOUS | flags, -1, 0);
    if (rc >= 0) {
        memcpy((void *)rc, copy, used);
        if (mprotect((void *)rc, length, prot)) {
            int err = errno;
            munmap((void *)rc, length);
            rc = -err;
        }
    }
done:
    munmap(copy, length);
    return rc;
}

long guest_mmap(long addr, long bytes, long prot, long flags, long fd, long offset, struct description *memory)
{
    /* Linux では旧ローダー向けの二つのフラグは効果を持たない。 */
    flags &= ~(MAP_DENYWRITE | MAP_EXECUTABLE);
    if (bytes <= 0 || bytes > INT64_MAX - 4095) return -EINVAL;
    size_t length = (bytes + 4095) & -4096L;
    if (flags & MAP_FIXED) {
        if ((uintptr_t)addr > UINTPTR_MAX - length) return -EINVAL;
        if (!contains(addr, addr + length))
            flags = (flags & ~MAP_FIXED) | MAP_FIXED_NOREPLACE;
    }
    struct area *a = malloc(sizeof *a), *spare = malloc(sizeof *spare);
    if (!a || !spare) {
        free(a);
        free(spare);
        return -ENOMEM;
    }
    int segment = !(flags & MAP_ANONYMOUS) && (flags & MAP_TYPE) == MAP_PRIVATE &&
                  ((prot & PROT_EXEC) || (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)));
    struct sites *sites = NULL;
    long base;
    if (memory) base = memfd_map(memory, addr, length, prot, flags, offset);
    else if (segment) base = load_segment(addr, length, prot, flags, fd, offset, &sites);
    else base = __pachaos_native_syscall(SYS_mmap, addr, bytes, prot, flags, fd, offset);
    if (base < 0) {
        free(sites);
        free(a);
        free(spare);
        return base;
    }
    remove_range(base, base + length, spare);
    install_sites(sites, base);
    struct area **link = &areas;
    while (*link && (*link)->start < (uintptr_t)base) link = &(*link)->next;
    *a = (struct area){base, base + length, *link, NULL,
        (flags & MAP_ANONYMOUS) && (flags & MAP_TYPE) == MAP_PRIVATE};
    *link = a;
    return base;
}

long guest_unmap(uintptr_t start, size_t bytes)
{
    if (!bytes || start % 4096 || bytes > UINTPTR_MAX - 4095) return -EINVAL;
    size_t length = (bytes + 4095) & -4096UL;
    if (start > UINTPTR_MAX - length) return -EINVAL;
    uintptr_t end = start + length;
    for (struct area *a = areas; a && a->start < end;) {
        if (a->end <= start) {
            a = a->next;
            continue;
        }
        uintptr_t lo = start > a->start ? start : a->start;
        uintptr_t hi = end < a->end ? end : a->end;
        struct area *spare = malloc(sizeof *spare);
        if (!spare) return -ENOMEM;
        if (munmap((void *)lo, hi - lo)) {
            free(spare);
            return -errno;
        }
        a = a->next;
        remove_range(lo, hi, spare);
    }
    return 0;
}

void memory_exec(void)
{
    unlock_all();
    while (areas) {
        struct area *a = areas;
        areas = a->next;
        /* exec の通知で Supervisor はまとめて参照を外す。 */
        if (a->shm && !--a->shm->pieces) free(a->shm);
        discard_sites(a->start, a->end);
        munmap((void *)a->start, a->end - a->start);
        free(a);
    }
}

void append_areas(struct virtual_file *v)
{
    for (struct area *a = areas; a; a = a->next)
        append_regions(v, a->start, a->end, "");
}

long shm_map(int id, int fd, uintptr_t addr, size_t bytes, unsigned flags)
{
    if (!bytes || addr > UINTPTR_MAX - bytes) return -EINVAL;
    struct area *a = malloc(sizeof *a), *spare = malloc(sizeof *spare);
    struct attachment *group = malloc(sizeof *group);
    if (!a || !spare || !group) {
        free(a); free(spare); free(group);
        return -ENOMEM;
    }
    unsigned prot = PROT_READ | (flags & SHM_RDONLY ? 0 : PROT_WRITE);
    unsigned placement = !addr ? PACHA_HINT : PACHA_FIXED;
    if ((flags & SHM_REMAP) && contains(addr, addr + bytes)) placement = PACHA_REPLACE;
    struct pacha_mapping map = {.source = fd, .address = addr, .bytes = bytes,
        .protection = prot, .ceiling = prot, .placement = placement};
    struct pacha_value result;
    long rc;
    if (placement == PACHA_REPLACE) {
        extern long __pacha_vm_remove(struct pacha_range, struct pacha_mapping *);
        rc = __pacha_vm_remove((struct pacha_range){addr, bytes}, &map);
        result.value = addr;
    } else {
        rc = pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1}, &result, 1);
    }
    if (rc) {
        free(a); free(spare); free(group);
        return rc == PACHA_BUSY || rc == PACHA_INVALID ? -EINVAL : -ENOMEM;
    }
    addr = result.value;
    remove_range(addr, addr + bytes, spare);
    struct area **link = &areas;
    while (*link && (*link)->start < addr) link = &(*link)->next;
    *group = (struct attachment){addr, 1, id};
    *a = (struct area){addr, addr + bytes, *link, group, 0};
    *link = a;
    return addr;
}

long shm_detach(uintptr_t base)
{
    struct attachment *group = NULL;
    for (struct area *a = areas; a; a = a->next) {
        if (!a->shm || a->shm->base != base) continue;
        group = a->shm;
        break;
    }
    if (!group) return -EINVAL;
    for (struct area *a = areas; a;) {
        struct area *next = a->next;
        if (a->shm == group) {
            int last = group->pieces == 1;
            long rc = guest_unmap(a->start, a->end - a->start);
            if (rc || last) return rc;
        }
        a = next;
    }
    return 0;
}

static int private_range(uintptr_t start, uintptr_t end)
{
    if (!contains(start, end)) return -ENOMEM;
    for (struct area *a = areas; a && a->start < end; a = a->next)
        if (a->end > start && !a->anonymous_private) return -EOPNOTSUPP;
    return 0;
}

long guest_lock(registers *r)
{
    if (r->rax == SYS_munlockall) {
        unlock_all();
        return 0;
    }
    if (r->rax == SYS_mlockall) {
        if (!(r->rdi & (MCL_CURRENT | MCL_FUTURE)) || (r->rdi & ~7UL)) return -EINVAL;
        return -EOPNOTSUPP;
    }
    if (!r->rsi) return 0;
    uintptr_t start = r->rdi & -4096UL;
    if (r->rsi > UINTPTR_MAX - r->rdi || r->rdi + r->rsi > UINTPTR_MAX - 4095) return -EINVAL;
    uintptr_t end = (r->rdi + r->rsi + 4095) & -4096UL;
    if (r->rax == SYS_munlock) {
        if (!contains(start, end)) return -ENOMEM;
        unlock_pages(start, end);
        return 0;
    }
    int rc = private_range(start, end);
    return rc ? rc : lock_pages(start, end);
}

long guest_advice(registers *r)
{
    uintptr_t start = r->rdi;
    size_t size = r->rsi;
    if (start % 4096 || size > UINTPTR_MAX - 4095) return -EINVAL;
    size = (size + 4095) & -4096UL;
    if (start > UINTPTR_MAX - size) return -ENOMEM;
    unsigned char *vec = (void *)r->rdx;
    if (r->rax == SYS_mincore) {
        if (size && !vec) return -EFAULT;
    } else {
        switch (r->rdx) {
        case MADV_NORMAL: case MADV_RANDOM: case MADV_SEQUENTIAL: case MADV_WILLNEED:
        case MADV_NOHUGEPAGE: case MADV_DONTDUMP: case MADV_DODUMP: break;
        case MADV_DONTNEED: case MADV_FREE:
            if (!size) return 0;
            if (locked_overlap(start, start + size)) return -EINVAL;
            /* ファイルから複製したページは破棄しても内容を再取得できない。 */
            int rc = private_range(start, start + size);
            if (rc) return rc;
            return pacha_sys_memory_advise(PACHA_LIBC_SELF, (struct pacha_range){start, size}) ? -EINVAL : 0;
        default: return -EINVAL;
        }
    }
    /* query は未割当の穴も一つの区間として返す。id がない場合は未マップ。 */
    for (uintptr_t at = start; at < start + size;) {
        struct pacha_region region;
        if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){at}, &region) ||
            !region.id || region.end <= at) return -ENOMEM;
        uintptr_t end = region.end < start + size ? region.end : start + size;
        if (r->rax == SYS_mincore) {
            vec[(at - start) / 4096] = !!region.resident;
            end = at + 4096;
        }
        at = end;
    }
    return 0;
}

/* 既存の私有ページは Memory の移動で引き継ぐ。空きの予約と末尾の
 * 拡張を先に行い、移動が失敗しても元の区間をそのまま使えるようにする。 */
long guest_remap(registers *r)
{
    uintptr_t start = r->rdi, dest = r->r8;
    size_t old = r->rsi, size = r->rdx;
    unsigned flags = r->r10;
    if (start % 4096 || !old || !size || size > INT64_MAX - 4095 || old > INT64_MAX - 4095 ||
        (flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED))) return -EINVAL;
    size = (size + 4095) & -4096UL;
    old = (old + 4095) & -4096UL;
    int fixed = flags & MREMAP_FIXED;
    if (start > UINTPTR_MAX - old || (fixed && (!(flags & MREMAP_MAYMOVE) || dest % 4096 ||
        !dest || dest > UINTPTR_MAX - size || (start < dest + size && dest < start + old)))) return -EINVAL;
    struct area **link = &areas;
    while (*link && (*link)->start < start) link = &(*link)->next;
    struct area *a = *link;
    if (!a || a->start != start || a->end != start + old) return -EFAULT;
    if (!a->anonymous_private) return -EOPNOTSUPP;
    if (!fixed && size <= old) {
        long rc = size == old ? 0 : guest_unmap(start + size, old - size);
        return rc ? rc : (long)start;
    }
    if (locked_overlap(start, start + old)) return -EAGAIN;
    if (fixed && size < old) return -EOPNOTSUPP;
    struct pacha_region last;
    if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){a->end - 1}, &last)) return -EFAULT;
    int mode = MAP_PRIVATE | MAP_ANONYMOUS;
    if (!fixed) {
        void *tail = mmap((void *)a->end, size - old, last.protection, mode | MAP_FIXED_NOREPLACE, -1, 0);
        if (tail != MAP_FAILED) {
            a->end = start + size;
            return start;
        }
        if (!(flags & MREMAP_MAYMOVE)) return -ENOMEM;
    }
    /* LPR 自身や既存ファイルの写像を上書きできないよう、移動先は空きに限る。 */
    void *range = mmap(fixed ? (void *)dest : NULL, size, last.protection,
                       mode | (fixed ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (range == MAP_FAILED) return -errno;
    dest = (uintptr_t)range;
    if (munmap(range, old)) {
        munmap(range, size);
        return -ENOMEM;
    }
    struct pacha_value result;
    if (pacha_sys_memory_move(PACHA_LIBC_SELF, (struct pacha_move){{start, old}, dest}, &result)) {
        if (size > old) munmap((void *)(dest + old), size - old);
        return -ENOMEM;
    }
    *link = a->next;
    link = &areas;
    while (*link && (*link)->start < dest) link = &(*link)->next;
    *a = (struct area){dest, dest + size, *link, NULL, 1};
    *link = a;
    return dest;
}
