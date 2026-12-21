#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include "../include/pachaos/files.h"
#include "../../../userland/filed/include/filed/client.h"

static int endpoint = -1;
/* 利用者のFD番号はカーネルが発行した端点そのもの。窓はopen中だけ保持する。 */
static struct open_file *files;
static size_t capacity;

void pacha_files_init(int port)
{
    endpoint = port;
}

static struct open_file *find_file(int fd)
{
    if (fd < 0 || (size_t)fd >= capacity || !files[fd].window) return NULL;
    return &files[fd];
}

static long remember(struct open_file f)
{
    if ((size_t)f.fd >= capacity) {
        size_t n = capacity ? capacity : 16;
        while (n <= (size_t)f.fd) n *= 2;
        struct open_file *next = realloc(files, n * sizeof *files);
        if (!next) {
            file_close(&f);
            return -ENOMEM;
        }
        memset(next + capacity, 0, (n - capacity) * sizeof *next);
        files = next;
        capacity = n;
    }
    files[f.fd] = f;
    return f.fd;
}

static long open_path(const char *path, unsigned flags, unsigned mode)
{
    struct open_file f;
    int rc = file_open(endpoint, path, flags, mode, 0, &f);
    return rc ? rc : remember(f);
}

static long attributes(struct open_file *file, struct stat *st)
{
    struct file_info info;
    long rc = file_call(file, (struct file_request){.op = FILE_STAT}, &info);
    if (!rc) *st = (struct stat){.st_ino = info.inode, .st_size = info.size,
        .st_mode = info.mode, .st_nlink = info.links, .st_uid = info.uid, .st_gid = info.gid,
        .st_blocks = info.blocks, .st_blksize = info.block_size};
    return rc;
}

static long stat_path(const char *path, struct stat *st)
{
    struct open_file f;
    int rc = file_open(endpoint, path, O_PATH, 0, 0, &f);
    if (rc) return rc;
    rc = attributes(&f, st);
    int closed = file_close(&f);
    return rc ? rc : closed;
}

static long transfer(struct open_file *file, void *buf, size_t length, int write)
{
    if (!write) return file_read(file, buf, length, -1);
    if (!length) return 0;
    if (length > FILE_WINDOW) length = FILE_WINDOW;
    memcpy(file->window, buf, length);
    struct file_request q = {.op = FILE_WRITE, .length = length};
    long n = file_call(file, q, NULL);
    return n > (long)length ? -EPROTO : n;
}

static long vector_io(struct open_file *file, struct iovec *v, long count, int write)
{
    if (count < 0 || count > 1024) return -EINVAL;
    long total = 0;
    for (long i = 0; i < count; ++i) {
        long n = transfer(file, v[i].iov_base, v[i].iov_len, write);
        if (n < 0) return total ? total : n;
        total += n;
        if ((size_t)n < v[i].iov_len) break;
    }
    return total;
}

/* ページ単位の私有写像では、読み取り専用のスナップショットをCOWで使う。 */
static long map_private(struct open_file *file, long addr, size_t size, int prot, int flags, long offset)
{
    if ((flags != MAP_PRIVATE && flags != MAP_SHARED) || (prot & ~(PROT_READ | PROT_WRITE))) return -EOPNOTSUPP;
    if (!size || offset < 0 || offset % 4096 || size > (size_t)(INT64_MAX - offset)) return -EINVAL;
    int shared = flags == MAP_SHARED;
    size_t rounded = (size + 4095) & ~(size_t)4095;
    if (shared && rounded > UINT32_MAX) return -E2BIG;
    if ((shared || size == rounded) && rounded <= UINT32_MAX) {
        uint64_t start;
        struct file_request request = {
            .op = shared ? FILE_SHARED : FILE_SNAPSHOT, .length = rounded,
            .flags = shared && (prot & PROT_WRITE), .offset = offset,
        };
        int fd = file_memory(file, request, &start);
        if (fd >= 0) {
            struct pacha_mapping map = {
                .address = (uintptr_t)addr & ~(uintptr_t)4095, .bytes = rounded, .offset = start,
                .source = fd, .placement = PACHA_HINT, .private_copy = !shared,
                .protection = prot, .ceiling = shared ? prot : PACHA_VM_READ | PACHA_VM_WRITE,
            };
            struct pacha_value result;
            int rc = pacha_sys_memory_map(PACHA_LIBC_SELF,
                (struct pacha_list){(uintptr_t)&map, 1}, &result, 1);
            pacha_sys_fd_close(fd);
            if (!rc) return result.value;
            return -ENOMEM;
        }
        if (shared || (fd != -E2BIG && fd != -EACCES && fd != -ENODEV)) return fd;
    }
    /* 大きな要求と端数のある要求は必要なバイトだけを読み込む。 */
    unsigned char *mem = mmap((void *)addr, size, PROT_READ | PROT_WRITE,
                              MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (mem == MAP_FAILED) return -errno;
    size_t pos = 0;
    while (pos < size) {
        long n = file_read(file, mem + pos, size - pos, offset + pos);
        if (n < 0) { munmap(mem, size); return n; }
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

int __pachaos_files(long n, long a, long b, long c, long d, long e, long f, long *value)
{
    if (endpoint < 0) return 0;
    switch (n) {
    case SYS_open: *value = open_path((void *)a, b, c); return 1;
    case SYS_openat: *value = open_path((void *)b, c, d); return 1;
    case SYS_stat: *value = stat_path((void *)a, (void *)b); return 1;
    case SYS_newfstatat:
        if (!d) { *value = stat_path((void *)b, (void *)c); return 1; }
        if (d != AT_EMPTY_PATH || *(char *)b) return 0;
        n = SYS_fstat;
        b = c;
        break;
    case SYS_mmap:
        if (d & MAP_ANONYMOUS) return 0;
        break;
    case SYS_fstat: case SYS_read: case SYS_write: case SYS_readv: case SYS_writev:
    case SYS_dup: case SYS_close: case SYS_lseek: case SYS_pread64: break;
    default: return 0;
    }
    struct open_file *file = find_file(n == SYS_mmap ? e : a);
    if (!file) return 0;
    if (n == SYS_dup) {
        struct open_file copy;
        int rc = file_dup(file, &copy);
        *value = rc ? rc : remember(copy);
        return 1;
    }
    switch (n) {
    case SYS_close: *value = file_close(file); break;
    case SYS_read: case SYS_write:
        *value = transfer(file, (void *)b, c, n == SYS_write); break;
    case SYS_readv: case SYS_writev:
        *value = vector_io(file, (void *)b, c, n == SYS_writev); break;
    case SYS_pread64: *value = d < 0 ? -EINVAL : file_read(file, (void *)b, c, d); break;
    case SYS_fstat: *value = attributes(file, (void *)b); break;
    case SYS_lseek:
        *value = file_call(file, (struct file_request){.op = FILE_SEEK, .offset = b, .flags = c}, NULL);
        break;
    case SYS_mmap: *value = map_private(file, a, b, c, d, f); break;
    default: return 0;
    }
    return 1;
}
