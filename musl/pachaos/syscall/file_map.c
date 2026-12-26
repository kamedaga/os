#define _GNU_SOURCE
#include "file_io.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>

/* 共有写像の同期先は元のFD番号が再利用されても変わらない。
 * 部分解除のため、まだ有効なページだけをビットで記録する。 */
struct view {
    struct view *next;
    struct open_file owner;
    uintptr_t start, end;
    size_t remaining, syncing;
    unsigned char removed[];
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct view *views;

static int overlaps(struct view *v, uintptr_t start, uintptr_t end, int remove)
{
    if (start < v->start) start = v->start;
    if (end > v->end) end = v->end;
    for (; start < end; start += 4096) {
        size_t i = (start - v->start) / 4096;
        unsigned mask = 1u << (i % 8);
        if (v->removed[i / 8] & mask) continue;
        if (!remove) return 1;
        v->removed[i / 8] |= mask;
        --v->remaining;
    }
    return 0;
}

static void free_view(struct view *v)
{
    /* fork 後は他の Task が同期用の端点を共有している。最後の参照が
     * 消えたときに FileD が切断を検出してファイルを閉じる。 */
    file_unmap(v->owner.window);
    pacha_sys_fd_close(v->owner.fd);
    free(v);
}

/* 同期中のmunmapを妨げないよう、対象だけを借りてからロックを外す。
 * 書き戻しの待機中に切断された写像は、最後の同期元が片付ける。 */
long __pacha_sync(uintptr_t addr, size_t len, int flags)
{
    if (addr % 4096 || (flags & ~(MS_ASYNC | MS_SYNC | MS_INVALIDATE)) ||
        ((flags & MS_SYNC) && (flags & MS_ASYNC)))
        return -EINVAL;
    if (len > UINTPTR_MAX - addr) return -ENOMEM;
    if (flags & MS_INVALIDATE) return -EOPNOTSUPP;
    if (!(flags & MS_SYNC) || !len) return 0;

    struct view *first[4], **selected = first;
    size_t capacity = 4, count;
    for (;;) {
        count = 0;
        pthread_mutex_lock(&lock);
        for (struct view *v = views; v; v = v->next) {
            if (!overlaps(v, addr, addr + len, 0)) continue;
            if (count < capacity) selected[count] = v;
            ++count;
        }
        if (count <= capacity) break;
        pthread_mutex_unlock(&lock);
        if (selected != first) free(selected);
        selected = calloc(count, sizeof *selected);
        if (!selected) return -ENOMEM;
        capacity = count;
    }
    for (size_t i = 0; i < count; ++i)
        ++selected[i]->syncing;
    pthread_mutex_unlock(&lock);

    long rc = 0;
    for (size_t i = 0; i < count; ++i) {
        struct view *v = selected[i];
        /* 資格情報を変更していても、写像作成時のファイルを同期する。
         * 共有窓には触れないので、親子が同時に同期しても上書きしない。 */
        long status = file_call(&v->owner, (struct file_request){.op = FILE_SYNC}, NULL);
        if (!rc) rc = status;
        pthread_mutex_lock(&lock);
        int last = !--v->syncing && !v->remaining;
        pthread_mutex_unlock(&lock);
        if (last) free_view(v);
    }
    if (selected != first) free(selected);
    return rc;
}

static struct view *retire_range(struct pacha_range range)
{
    struct view *retired = NULL;
    struct view **next = &views;
    while (*next) {
        struct view *v = *next;
        overlaps(v, range.address, range.address + range.bytes, 1);
        if (v->remaining) {
            next = &v->next;
            continue;
        }
        *next = v->next;
        if (!v->syncing) {
            v->next = retired;
            retired = v;
        }
    }
    return retired;
}

/* free 自身も munmap を呼ぶため、解放はロックの外で行う。 */
static void release_retired(struct view *retired)
{
    while (retired) {
        struct view *next = retired->next;
        free_view(retired);
        retired = next;
    }
}

long __pacha_vm_remove(struct pacha_range range, struct pacha_mapping *replacement)
{
    struct pacha_value result;
    pthread_mutex_lock(&lock);
    long rc = replacement
                  ? pacha_sys_memory_map(PACHA_LIBC_SELF,
                                         (struct pacha_list){(uintptr_t)replacement, 1}, &result, 1)
                  : pacha_sys_memory_unmap(PACHA_LIBC_SELF, range);
    struct view *retired = rc ? NULL : retire_range(range);
    pthread_mutex_unlock(&lock);
    release_retired(retired);
    return rc;
}

/* 固定配置ではファイル部分と EOF 後の匿名部分を一括で置換する。
 * 途中で資源が尽きても旧写像と msync の対象は両方とも維持される。 */
static long install(struct open_file *file, struct pacha_mapping *maps, unsigned count)
{
    struct view *v = NULL;
    if (!maps->private_copy) {
        size_t pages = maps->bytes / 4096;
        v = calloc(1, sizeof *v + (pages + 7) / 8);
        if (!v) return -ENOMEM;
        int rc = file_dup(file, &v->owner);
        if (rc) {
            free(v);
            return rc;
        }
        v->remaining = pages;
    }

    struct pacha_value address[2];
    struct view *retired = NULL;
    struct pacha_list list = {(uintptr_t)maps, count};
    pthread_mutex_lock(&lock);
    long rc = pacha_sys_memory_map(PACHA_LIBC_SELF, list, address, count);
    if (!rc && maps->placement == PACHA_REPLACE) {
        size_t size = maps->bytes + (count == 2 ? maps[1].bytes : 0);
        retired = retire_range((struct pacha_range){address[0].value, size});
    }
    if (!rc && v) {
        v->start = address[0].value;
        v->end = v->start + maps->bytes;
        v->next = views;
        views = v;
    }
    pthread_mutex_unlock(&lock);
    release_retired(retired);

    if (!rc) return address[0].value;
    if (v) {
        file_close(&v->owner);
        free(v);
    }
    if (rc == PACHA_BUSY && maps->placement == PACHA_FIXED) return -EEXIST;
    if (rc == PACHA_INVALID) return -EINVAL;
    return rc == PACHA_DENIED ? -EACCES : -ENOMEM;
}

static long map_private(struct open_file *file, struct pacha_mapping map, size_t backed)
{
    if (backed > map.bytes || backed % 4096) return -EPROTO;
    if (backed == map.bytes) return install(file, &map, 1);

    struct pacha_mapping tail = map;
    tail.source = PACHA_NO_FD;
    tail.offset = 0;
    if (!backed) return install(file, &tail, 1);

    /* HINT は各要素の位置を独立に選ぶ。先に連続した仮想範囲を確保し、
     * ファイル部分だけを置き換える。予約の段階では実ページを消費しない。 */
    if (map.placement == PACHA_HINT) {
        long base = install(file, &tail, 1);
        if (base < 0) return base;
        map.address = base;
        map.placement = PACHA_REPLACE;
        map.bytes = backed;
        long result = install(file, &map, 1);
        if (result < 0) munmap((void *)base, tail.bytes);
        return result;
    }

    tail.address += backed;
    tail.bytes -= backed;
    map.bytes = backed;
    struct pacha_mapping parts[] = {map, tail};
    return install(file, parts, 2);
}

long __pacha_file_map_handle(int port, uint64_t handle, long addr, size_t size, int prot, int flags,
                             long offset)
{
    if ((flags & MAP_TYPE) != MAP_PRIVATE) return -EINVAL;
    if (flags & ~(MAP_TYPE | MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_NORESERVE))
        return -EOPNOTSUPP;
    if (prot & ~(PROT_READ | PROT_WRITE)) return -EOPNOTSUPP;
    if (!size || offset < 0 || offset % 4096 || size > (size_t)(INT64_MAX - offset))
        return -EINVAL;

    unsigned placement = PACHA_HINT;
    if (flags & MAP_FIXED_NOREPLACE) placement = PACHA_FIXED;
    else if (flags & MAP_FIXED) placement = PACHA_REPLACE;
    if (placement != PACHA_HINT && addr % 4096) return -EINVAL;

    size_t rounded = (size + 4095) & ~(size_t)4095;
    if (rounded > UINT32_MAX) return -E2BIG;
    if (placement != PACHA_HINT && (uintptr_t)addr > UINTPTR_MAX - rounded) return -EINVAL;
    struct file_request request = {
        .op = FILE_SNAPSHOT,
        .length = rounded,
        .flags = 0,
        .offset = offset,
    };
    uint64_t start, backed;
    int fd = file_memory_handle(port, handle, request, &start, &backed);
    if (fd < 0) return fd;
    struct pacha_mapping map = {
        .address = (uintptr_t)addr & ~(uintptr_t)4095,
        .bytes = rounded,
        .offset = start,
        .source = fd,
        .placement = placement,
        .private_copy = 1,
        .protection = prot ? prot | PROT_READ : 0,
        .ceiling = PACHA_VM_READ | PACHA_VM_WRITE,
    };
    long result = map_private(NULL, map, backed);
    pacha_sys_fd_close(fd);
    return result;
}

long __pacha_file_map(struct open_file *file, long addr, size_t size, int prot, int flags,
                      long offset)
{
    int shared = (flags & MAP_TYPE) == MAP_SHARED;
    if (!shared && (flags & MAP_TYPE) != MAP_PRIVATE) return -EINVAL;
    if (flags & ~(MAP_TYPE | MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_NORESERVE))
        return -EOPNOTSUPP;
    if (prot & ~(PROT_READ | PROT_WRITE)) return -EOPNOTSUPP;
    if (!size || offset < 0 || offset % 4096 || size > (size_t)(INT64_MAX - offset))
        return -EINVAL;

    unsigned placement = PACHA_HINT;
    if (flags & MAP_FIXED_NOREPLACE) placement = PACHA_FIXED;
    else if (flags & MAP_FIXED) placement = PACHA_REPLACE;
    if (placement != PACHA_HINT && addr % 4096) return -EINVAL;

    size_t rounded = (size + 4095) & ~(size_t)4095;
    if (rounded > UINT32_MAX) return -E2BIG;
    if (placement != PACHA_HINT && (uintptr_t)addr > UINTPTR_MAX - rounded) return -EINVAL;
    struct file_request request = {
        .op = shared ? FILE_SHARED : FILE_SNAPSHOT,
        .length = rounded,
        .flags = shared && (prot & PROT_WRITE),
        .offset = offset,
    };
    uint64_t start, backed;
    int fd = file_memory(file, request, &start, &backed);
    if (fd < 0) return fd;
    struct pacha_mapping map = {
        .address = (uintptr_t)addr & ~(uintptr_t)4095,
        .bytes = rounded,
        .offset = start,
        .source = fd,
        .placement = placement,
        .private_copy = !shared,
        .protection = prot ? prot | PROT_READ : 0,
        .ceiling = shared ? (prot | PROT_READ) : PACHA_VM_READ | PACHA_VM_WRITE,
    };
    long result = shared ? install(file, &map, 1) : map_private(file, map, backed);
    pacha_sys_fd_close(fd);
    return result;
}

/* 検査済みの実行ページにも共有写像と同じ置換・退役処理を使う。 */
long __pacha_map_code(int fd, uintptr_t address, size_t length, int flags)
{
    unsigned placement = PACHA_HINT;
    if (flags & MAP_FIXED_NOREPLACE)
        placement = PACHA_FIXED;
    else if (flags & MAP_FIXED)
        placement = PACHA_REPLACE;

    struct pacha_mapping map = {
        .address = address,
        .bytes = length,
        .source = fd,
        .protection = PACHA_VM_READ | PACHA_VM_EXEC,
        .ceiling = PACHA_VM_READ | PACHA_VM_EXEC,
        .private_copy = 1,
        .placement = placement,
    };
    return install(NULL, &map, 1);
}
