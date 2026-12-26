#define _GNU_SOURCE
#include "descriptors.h"
#include <filed/scan.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>

/* 内容は Memory が持つ。オフセットと長さは dup と fork の両方で
 * 共有するため、各 Task の FD 表ではなく共有ページの中で更新する。 */
long memfd_new(const char *name, unsigned flags)
{
    if (!name) {
        return -EFAULT;
    }
    if (strnlen(name, 250) == 250 || flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING)) {
        return -EINVAL;
    }
    if (reserve_handles(2)) {
        return -EMFILE;
    }
    struct pacha_alloc alloc = {
        {-1, 0,
         PACHA_R_READ | PACHA_R_WRITE | PACHA_R_RESIZE | PACHA_R_TRANSFER | PACHA_R_INSPECT},
        0};
    int handle = pacha_sys_memory_create(alloc);
    if (handle < 0) {
        return -ENOMEM;
    }
    int fd = install_stream(MEMFILE, handle, O_RDWR | (flags & MFD_CLOEXEC ? O_CLOEXEC : 0));
    if (fd < 0) {
        return fd;
    }
    struct shared_state *state = description_for(fd)->state;
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&state->mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    state->uid = current_credentials()->user.fs;
    state->gid = current_credentials()->group.fs;
    if (!(flags & MFD_ALLOW_SEALING)) {
        state->seals = F_SEAL_SEAL;
    }
    return fd;
}

long memory_map_fd(int fd, long addr, size_t length, int prot, int flags, long offset, int ceiling)
{
    int placement = flags & MAP_FIXED_NOREPLACE ? PACHA_FIXED
                    : flags & MAP_FIXED         ? PACHA_REPLACE
                                                : PACHA_HINT;
    struct pacha_mapping region = {.source = fd,
                                   .address = placement == PACHA_HINT ? addr & -4096L : addr,
                                   .offset = offset,
                                   .bytes = length,
                                   .protection = prot,
                                   .ceiling = ceiling,
                                   .placement = placement,
                                   .private_copy = !!(flags & MAP_PRIVATE)};
    if (placement == PACHA_REPLACE) {
        /* 上書き先が FileD の共有写像なら同期対象からも外す。 */
        extern long __pacha_vm_remove(struct pacha_range, struct pacha_mapping *);
        long rc = __pacha_vm_remove((struct pacha_range){addr, length}, &region);
        return rc ? -ENOMEM : addr;
    }
    struct pacha_value result;
    struct pacha_list list = {(uintptr_t)&region, 1};
    int rc = pacha_sys_memory_map(PACHA_LIBC_SELF, list, &result, 1);
    if (rc == PACHA_INVALID) {
        return -EINVAL;
    }
    if (rc == PACHA_DENIED) {
        return -EACCES;
    }
    if (rc == PACHA_BUSY) {
        return -EEXIST;
    }
    return rc ? -ENOMEM : (long)result.value;
}

static long private_code(struct description *, long, size_t, long, long);

long memfd_map(struct description *s, long addr, size_t length, long prot, long flags,
               long offset)
{
    if (offset < 0 || offset % 4096 || length > (size_t)(INT64_MAX - offset)) {
        return -EINVAL;
    }
    if ((flags & MAP_TYPE) != MAP_PRIVATE && (flags & MAP_TYPE) != MAP_SHARED) {
        return -EINVAL;
    }
    if (prot == (PROT_READ | PROT_EXEC) && (flags & MAP_TYPE) == MAP_PRIVATE)
        return private_code(s, addr, length, flags, offset);
    if (prot & ~(PROT_READ | PROT_WRITE)) {
        return -EACCES;
    }
    struct shared_state *state = s->state;
    pthread_mutex_lock(&state->mutex);
    int ceiling = PROT_READ | PROT_WRITE;
    if ((flags & MAP_SHARED) && (state->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))) {
        ceiling = PROT_READ;
    }
    long result =
        prot & ~ceiling ? -EPERM : memory_map_fd(s->handle, addr, length, prot, flags, offset, ceiling);
    pthread_mutex_unlock(&state->mutex);
    return result;
}

static int resize(struct description *s, long size)
{
    struct shared_state *state = s->state;
    if (size < 0) {
        return -EINVAL;
    }
    if (size == state->length) {
        return 0;
    }
    if (state->seals & (size < state->length ? F_SEAL_SHRINK : F_SEAL_GROW)) {
        return -EPERM;
    }
    int rc = pacha_sys_memory_resize(s->handle, (struct pacha_value){size});
    if (rc) {
        return rc == PACHA_BUSY ? -EBUSY : -EFBIG;
    }
    state->length = size;
    return 0;
}

/* 一時マップはゲストの VMA に登録せず、コピーが済んだ時点で外す。 */
static long transfer(struct description *s, void *buffer, size_t count, long offset,
                     int writing)
{
    struct shared_state *state = s->state;
    if (offset < 0 || count > (size_t)(INT64_MAX - offset)) {
        return -EINVAL;
    }
    if (!count) {
        return 0;
    }
    if (!buffer) {
        return -EFAULT;
    }
    if (writing) {
        if (state->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) {
            return -EPERM;
        }
        if (offset + (long)count > state->length) {
            int rc = resize(s, offset + count);
            if (rc) {
                return rc;
            }
        }
    } else {
        if (offset >= state->length) {
            return 0;
        }
        if (count > (size_t)(state->length - offset)) {
            count = state->length - offset;
        }
    }
    long skip = offset % 4096;
    size_t bytes = (skip + count + 4095) & -4096UL;
    int prot = PROT_READ | (writing ? PROT_WRITE : 0);
    long base = memory_map_fd(s->handle, 0, bytes, prot, MAP_SHARED, offset - skip, prot);
    if (base < 0) {
        return base;
    }
    void *window = (void *)(base + skip);
    if (writing) {
        memcpy(window, buffer, count);
    } else {
        memcpy(buffer, window, count);
    }
    pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){base, bytes});
    return count;
}

/* libffi はトランポリンを memfd に書き、予約済みの範囲へ私有 RX で置く。
 * 元の FD や共有写像から後で変更されても、検査した命令だけが残るように
 * 転送できない別の Memory へ複製し、書込み窓を閉じてから map_code に渡す。 */
static long private_code(struct description *s, long addr, size_t length, long flags, long offset)
{
    if (flags & ~(MAP_TYPE | MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_NORESERVE))
        return -EOPNOTSUPP;
    if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && addr % 4096)
        return -EINVAL;
    struct pacha_alloc alloc = {{-1, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_MAP_EXEC}, length};
    int code = pacha_sys_memory_create(alloc);
    if (code < 0) return -ENOMEM;
    int rw = PROT_READ | PROT_WRITE;
    long copy = memory_map_fd(code, 0, length, rw, MAP_SHARED, 0, rw);
    long result = copy;
    if (copy >= 0) {
        struct shared_state *state = s->state;
        pthread_mutex_lock(&state->mutex);
        /* 最後のページの EOF 以降は新規 Memory のゼロのまま残す。 */
        result = state->length <= offset + (long)length - 4096 ? -EINVAL :
                 transfer(s, (void *)copy, length, offset, 0);
        pthread_mutex_unlock(&state->mutex);
        if (result >= 0) result = scan_segment((void *)copy, length, NULL);
        if (pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){copy, length}))
            result = -EIO;
        if (result >= 0) result = map_code(code, (uintptr_t)addr & -4096UL, length, flags);
    }
    pacha_sys_fd_close(code);
    return result;
}

static long operate(struct description *s, registers *r)
{
    struct shared_state *state = s->state;
    long cmd = r->rsi, arg = r->rdx;
    switch (r->rax) {
    case SYS_fstat:
        if (!cmd) {
            return -EFAULT;
        }
        *(struct stat *)cmd = (struct stat){.st_mode = S_IFREG | 0777,
                                            .st_nlink = 0,
                                            .st_size = state->length,
                                            .st_blksize = 4096,
                                            .st_uid = state->uid,
                                            .st_gid = state->gid};
        return 0;
    case SYS_fsync:
        return 0;
    case SYS_ftruncate:
        return resize(s, cmd);
    case SYS_lseek: {
        long start = arg == SEEK_SET   ? 0
                     : arg == SEEK_CUR ? state->position
                     : arg == SEEK_END ? state->length
                                       : -1;
        if (start < 0 || cmd < -start || cmd > INT64_MAX - start) {
            return -EINVAL;
        }
        return state->position = start + cmd;
    }
    case SYS_fcntl:
        switch (cmd) {
        case F_GETFL:
            return state->flags;
        case F_SETFL:
            state->flags = O_RDWR | (arg & (O_APPEND | O_NONBLOCK));
            return 0;
        case F_GET_SEALS:
            return state->seals;
        case F_ADD_SEALS:
            if (arg & ~(F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) {
                return -EINVAL;
            }
            if (state->seals & F_SEAL_SEAL) {
                return -EPERM;
            }
            /* memfd_map と同じ共有 mutex を照会から封印の公開まで保持する。
             * fork で継承した写像も最後の解除まで残る。照会に失敗した場合も
             * 書込み不能を保証できないので、要求された封印は一つも加えない。 */
            if ((arg & F_SEAL_WRITE) && pacha_sys_memory_write_mapped(s->handle) != 0)
                return -EBUSY;
            state->seals |= arg;
            return 0;
        default:
            return -EINVAL;
        }
    case SYS_pread64:
    case SYS_pwrite64:
        return transfer(s, (void *)cmd, arg, r->r10, r->rax == SYS_pwrite64);
    case SYS_read:
    case SYS_write:
    case SYS_readv:
    case SYS_writev:
        break;
    default:
        return -ENOSYS;
    }
    int writing = r->rax == SYS_write || r->rax == SYS_writev;
    int vector = r->rax == SYS_writev || r->rax == SYS_readv;
    struct iovec one = {(void *)cmd, arg};
    struct iovec *iov = vector ? (void *)cmd : &one;
    long n = vector ? arg : 1;
    if (n < 0 || n > 1024) {
        return -EINVAL;
    }
    if (n && !iov) {
        return -EFAULT;
    }
    long pos = writing && (state->flags & O_APPEND) ? state->length : state->position;
    long total = 0;
    for (int i = 0; i < n; ++i) {
        long rc = transfer(s, iov[i].iov_base, iov[i].iov_len, pos, writing);
        if (rc < 0) {
            return total ? total : rc;
        }
        total += rc;
        pos += rc;
        if (rc) {
            state->position = pos;
        }
        if ((size_t)rc < iov[i].iov_len) {
            break;
        }
    }
    return total;
}

long memfd_call(struct description *s, registers *r)
{
    pthread_mutex_lock(&s->state->mutex);
    long result = operate(s, r);
    pthread_mutex_unlock(&s->state->mutex);
    return result;
}
