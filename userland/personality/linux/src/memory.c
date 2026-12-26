#define _GNU_SOURCE
#include "virtual.h"
#include "../decoder/patch_scan.h"
#include <pacha/invoke.h>
#include <pachaos/files.h>
#include <filed/wire.h>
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
    enum { AREA_OTHER, AREA_PRIVATE_ANON, AREA_FILE_CODE } kind;
};
static struct area *areas;

/* native の割当は既定の鍵0に残す。公開前に鍵1へ移せない場合、
 * 半端な写像を返して実行を続けることはできない。 */
void guest_pages(uintptr_t start, size_t bytes)
{
    if (!linux_pku) return;
    struct pacha_key key = {{start, bytes}, 1};
    if (pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_KEY, PACHA_LIBC_SELF,
                     &key, sizeof key, NULL, 0))
        _Exit(126);
}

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

static bool executable(uintptr_t address)
{
    struct pacha_region region;
    return !pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){address}, &region) &&
           (region.protection & PACHA_VM_EXEC);
}

/* x86 では命令の途中からも実行できる。隣の RX ページから始まる
 * WRPKRU も拒否するため、公開する範囲の両端を最大2バイト延ばす。 */
bool safe_code(uintptr_t start, size_t bytes)
{
    if (!linux_pku) return true;
    uintptr_t end = start + bytes;
    if (start && executable(start - 1)) start -= 2;
    if (executable(end)) end += 2;
    const unsigned char *p = (const void *)start;
    for (; (uintptr_t)p + 2 < end; ++p)
        if (p[0] == 0x0f && p[1] == 0x01 && p[2] == 0xef)
            return false;
    return true;
}

extern long __pacha_vm_remove(struct pacha_range, struct pacha_mapping *);

long map_code(int fd, uintptr_t address, size_t bytes, int flags)
{
    if (!linux_pku) return __pacha_map_code(fd, address, bytes, flags);
    /* FileD の不変なコード像をまず R で受ける。他スレッドが検査前に
     * 実行できないようにし、固定配置では共有写像の記録も同時に外す。 */
    struct pacha_mapping map = {
        .source = fd, .address = address, .bytes = bytes, .private_copy = 1,
        .protection = PACHA_VM_READ, .ceiling = PACHA_VM_READ | PACHA_VM_WRITE | PACHA_VM_EXEC,
        .placement = flags & MAP_FIXED_NOREPLACE ? PACHA_FIXED :
                     flags & MAP_FIXED ? PACHA_REPLACE : PACHA_HINT,
    };
    struct pacha_value result = {address};
    long rc = map.placement == PACHA_REPLACE ?
        __pacha_vm_remove((struct pacha_range){address, bytes}, &map) :
        pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1}, &result, 1);
    if (rc) return rc == PACHA_BUSY ? -EEXIST : -ENOMEM;
    address = result.value;
    /* glibc の pkey_set などは命令境界が確定した場合だけ私有 COW で
     * トラップに置く。共有元やディスクのバイト列には書き込まない。 */
    if (!safe_code(address, bytes)) {
        if (mprotect((void *)address, bytes, PROT_READ | PROT_WRITE) ||
            lpr_trap_wrpkru((void *)address, bytes) || mprotect((void *)address, bytes, PROT_READ) ||
            !safe_code(address, bytes)) {
            munmap((void *)address, bytes);
            return -EACCES;
        }
    }
    if (mprotect((void *)address, bytes, PROT_READ | PROT_EXEC)) {
        munmap((void *)address, bytes);
        return -EACCES;
    }
    return address;
}

static long load_segment(long addr, size_t length, int prot, int flags, int fd, long offset)
{
    if (offset < 0 || offset % 4096 || length > (size_t)(INT64_MAX - offset))
        return -EINVAL;
    if (prot & ~(PROT_READ | PROT_EXEC))
        return -EINVAL;
    if (flags & ~(MAP_TYPE | MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_NORESERVE))
        return -EOPNOTSUPP;
    if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && addr % 4096)
        return -EINVAL;

    int code = __pacha_file_code(fd, offset, length);
    if (code < 0)
        return code;
    long base = map_code(code, (uintptr_t)addr & ~4095UL, length, flags);
    pacha_sys_fd_close(code);
    return base;
}

long guest_mmap(long addr, long bytes, long prot, long flags, long fd, long offset, struct description *memory)
{
    /* Linux では旧ローダー向けの二つのフラグは効果を持たない。 */
    flags &= ~(MAP_DENYWRITE | MAP_EXECUTABLE);
    if (bytes <= 0 || bytes > INT64_MAX - 4095) return -EINVAL;
    size_t length = (bytes + 4095) & -4096L;
    /* 共有・書込み可能な別名が残るコードは検査後の不変性を保てない。 */
    if (linux_pku && (prot & PROT_EXEC) &&
        ((prot & PROT_WRITE) || (flags & MAP_TYPE) != MAP_PRIVATE || (flags & MAP_ANONYMOUS)))
        return -EACCES;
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
                  (prot & PROT_EXEC);
    long base;
    if (memory && memory->drm) base = drm_map(memory->drm, addr, length, prot, flags, offset);
    else if (memory) base = memfd_map(memory, addr, length, prot, flags, offset);
    else if (segment) base = load_segment(addr, length, prot, flags, fd, offset);
    else base = __pachaos_native_syscall(SYS_mmap, addr, bytes, prot, flags, fd, offset);
    if (base < 0) {
        free(a);
        free(spare);
        return base;
    }
    guest_pages(base, length);
    remove_range(base, base + length, spare);
    struct area **link = &areas;
    while (*link && (*link)->start < (uintptr_t)base) link = &(*link)->next;
    *a = (struct area){base, base + length, *link, NULL, AREA_OTHER};
    if (!memory && segment) a->kind = AREA_FILE_CODE;
    else if ((flags & MAP_ANONYMOUS) && (flags & MAP_TYPE) == MAP_PRIVATE)
        a->kind = AREA_PRIVATE_ANON;
    *link = a;
    return base;
}

/* 配列が複数の写像にまたがる場合も、書き出す前に全範囲を調べる。
 * ゲストからの mmap と munmap は同じ runtime_lock を使う。 */
bool guest_accessible(const void *ptr, size_t bytes, unsigned permission)
{
    uintptr_t at = (uintptr_t)ptr;
    if (!bytes) {
        return true;
    }

    /* 先頭ページはLPRの命令列であり、Linuxのバッファには使えない。 */
    if (at < 4096 || bytes > UINTPTR_MAX - at) {
        return false;
    }

    uintptr_t end = at + bytes;
    while (at < end) {
        struct pacha_region region;
        struct pacha_value address = {at};
        int error = pacha_sys_memory_query(PACHA_LIBC_SELF, address, &region);
        if (error || !region.id || region.start > at || region.end <= at) {
            return false;
        }

        if (linux_pku && region.key != 1) return false;
        if ((region.protection & permission) != permission) {
            return false;
        }

        at = region.end;
    }

    return true;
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
        munmap((void *)a->start, a->end - a->start);
        free(a);
    }
}

/* /proc/self/maps は ELF、インタプリタ、スタックも mmap と同じアドレス順。
 * glibc はスタック直前のマッピングの末尾をスタックの下限として使う。 */
void append_areas(struct virtual_file *v, struct image_range *image, size_t count)
{
    for (size_t i = 1; i < count; ++i) {
        struct image_range next = image[i];
        size_t j = i;
        while (j && image[j - 1].start > next.start) {
            image[j] = image[j - 1];
            --j;
        }
        image[j] = next;
    }
    struct area *a = areas;
    for (size_t i = 0; i < count; ++i) {
        while (a && a->start < image[i].start) {
            append_regions(v, a->start, a->end, "");
            a = a->next;
        }
        append_regions(v, image[i].start, image[i].start + image[i].size, image[i].name);
    }
    for (; a; a = a->next) append_regions(v, a->start, a->end, "");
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
    guest_pages(addr, bytes);
    remove_range(addr, addr + bytes, spare);
    struct area **link = &areas;
    while (*link && (*link)->start < addr) link = &(*link)->next;
    *group = (struct attachment){addr, 1, id};
    *a = (struct area){addr, addr + bytes, *link, group, AREA_OTHER};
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
        if (a->end > start && a->kind != AREA_PRIVATE_ANON) return -EOPNOTSUPP;
    return 0;
}

long guest_protect(uintptr_t start, size_t bytes, int prot)
{
    if (!start && bytes) return -EACCES;
    if (!linux_pku || !bytes)
        return __pachaos_native_syscall(SYS_mprotect, start, bytes, prot, 0, 0, 0);
    if (start % 4096 || bytes > INT64_MAX - 4095) return -EINVAL;
    bytes = (bytes + 4095) & -4096UL;
    if (!guest_accessible((void *)start, bytes, 0)) return -EACCES;
    /* map_code の書込み権限は命令の置換専用。途中で R に戻した場合も
     * ファイル由来のコードをゲストに書き換えさせない。 */
    if (prot & PROT_WRITE) {
        if (prot & PROT_EXEC) return -EACCES;
        for (struct area *a = areas; a && a->start < start + bytes; a = a->next)
            if (a->end > start && a->kind == AREA_FILE_CODE) return -EACCES;
    }
    if (prot & PROT_EXEC) {
        if (!guest_accessible((void *)start, bytes, PACHA_VM_EXEC)) {
            /* JIT は匿名私有ページだけを許す。検査中は他スレッドの書込みを
             * 止める。拒否時に元の権限を戻せるよう均一な範囲に限定する。 */
            if (!contains(start, start + bytes)) return -EACCES;
            for (struct area *a = areas; a && a->start < start + bytes; a = a->next)
                if (a->end > start && a->kind == AREA_OTHER) return -EACCES;
            struct pacha_region region;
            if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){start}, &region))
                return -EFAULT;
            int old = region.protection;
            for (uintptr_t at = region.end; at < start + bytes; at = region.end)
                if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){at}, &region) ||
                    region.protection != (unsigned)old) return -EACCES;
            if (mprotect((void *)start, bytes, PROT_READ)) return -errno;
            if (safe_code(start, bytes) && !mprotect((void *)start, bytes, prot)) return 0;
            if (mprotect((void *)start, bytes, old)) _Exit(126);
            return -EACCES;
        }
    }
    return __pachaos_native_syscall(SYS_mprotect, start, bytes, prot, 0, 0, 0);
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
    if (a->kind != AREA_PRIVATE_ANON) return -EOPNOTSUPP;
    if (!fixed && size <= old) {
        long rc = size == old ? 0 : guest_unmap(start + size, old - size);
        return rc ? rc : (long)start;
    }
    if (locked_overlap(start, start + old)) return -EAGAIN;
    if (fixed && size < old) return -EOPNOTSUPP;
    /* 移動すると検査済みの命令列の隣接ページが変わる。 */
    if (linux_pku) {
        for (uintptr_t at = start; at < a->end;) {
            struct pacha_region region;
            if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){at}, &region) ||
                !region.id || (region.protection & PACHA_VM_EXEC)) return -EACCES;
            at = region.end;
        }
    }
    struct pacha_region last;
    if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){a->end - 1}, &last)) return -EFAULT;
    int mode = MAP_PRIVATE | MAP_ANONYMOUS;
    if (!fixed) {
        void *tail = mmap((void *)a->end, size - old, last.protection, mode | MAP_FIXED_NOREPLACE, -1, 0);
        if (tail != MAP_FAILED) {
            guest_pages(a->end, size - old);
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
    if (size > old) guest_pages(dest + old, size - old);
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
    *a = (struct area){dest, dest + size, *link, NULL, AREA_PRIVATE_ANON};
    *link = a;
    return dest;
}
