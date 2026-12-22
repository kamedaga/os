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

static long install(struct open_file *file, struct pacha_mapping *map)
{
    struct view *v = NULL;
    if (!map->private_copy) {
        size_t pages = map->bytes / 4096;
        v = calloc(1, sizeof *v + (pages + 7) / 8);
        if (!v) return -ENOMEM;
        int rc = file_dup(file, &v->owner);
        if (rc) {
            free(v);
            return rc;
        }
        v->remaining = pages;
    }
    struct pacha_value result;
    pthread_mutex_lock(&lock);
    long rc =
        pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)map, 1}, &result, 1);
    if (!rc && v) {
        v->start = result.value;
        v->end = v->start + map->bytes;
        v->next = views;
        views = v;
    }
    pthread_mutex_unlock(&lock);
    if (!rc) return result.value;
    if (v) {
        file_close(&v->owner);
        free(v);
    }
    return rc == PACHA_DENIED ? -EACCES : -ENOMEM;
}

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

long __pacha_vm_remove(struct pacha_range range, struct pacha_mapping *replacement)
{
    struct view *retired = NULL;
    struct pacha_value result;
    pthread_mutex_lock(&lock);
    long rc = replacement
                  ? pacha_sys_memory_map(PACHA_LIBC_SELF,
                                         (struct pacha_list){(uintptr_t)replacement, 1}, &result, 1)
                  : pacha_sys_memory_unmap(PACHA_LIBC_SELF, range);
    if (!rc) {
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
    }
    pthread_mutex_unlock(&lock);
    /* free自身もmunmapを呼ぶため、解放はロックの外で行う。 */
    while (retired) {
        struct view *v = retired;
        retired = v->next;
        free_view(v);
    }
    return rc;
}

/* ページ単位の私有写像では、読み取り専用のスナップショットをCOWで使う。 */
long __pacha_file_map(struct open_file *file, long addr, size_t size, int prot, int flags,
                      long offset)
{
    if ((flags != MAP_PRIVATE && flags != MAP_SHARED) || (prot & ~(PROT_READ | PROT_WRITE)))
        return -EOPNOTSUPP;
    if (!size || offset < 0 || offset % 4096 || size > (size_t)(INT64_MAX - offset)) return -EINVAL;
    int shared = flags == MAP_SHARED;
    size_t rounded = (size + 4095) & ~(size_t)4095;
    if (shared && rounded > UINT32_MAX) return -E2BIG;
    if ((shared || size == rounded) && rounded <= UINT32_MAX) {
        uint64_t start;
        struct file_request request = {
            .op = shared ? FILE_SHARED : FILE_SNAPSHOT,
            .length = rounded,
            .flags = shared && (prot & PROT_WRITE),
            .offset = offset,
        };
        int fd = file_memory(file, request, &start);
        if (fd >= 0) {
            struct pacha_mapping map = {
                .address = (uintptr_t)addr & ~(uintptr_t)4095,
                .bytes = rounded,
                .offset = start,
                .source = fd,
                .placement = PACHA_HINT,
                .private_copy = !shared,
                .protection = prot ? prot | PROT_READ : 0,
                .ceiling = shared ? (prot | PROT_READ) : PACHA_VM_READ | PACHA_VM_WRITE,
            };
            long result = install(file, &map);
            pacha_sys_fd_close(fd);
            return result;
        }
        if (shared || (fd != -E2BIG && fd != -EACCES && fd != -ENODEV)) return fd;
    }
    /* 大きな要求と端数のある要求は必要なバイトだけを読み込む。 */
    unsigned char *mem =
        mmap((void *)addr, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (mem == MAP_FAILED) return -errno;
    size_t pos = 0;
    while (pos < size) {
        long n = file_read(file, mem + pos, size - pos, offset + pos);
        if (n < 0) {
            munmap(mem, size);
            return n;
        }
        if (!n) break;
        pos += n;
    }
    if (mprotect(mem, size, prot)) {
        int err = errno;
        munmap(mem, size);
        return -err;
    }
    return (long)mem;
}
