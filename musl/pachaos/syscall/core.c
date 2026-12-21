#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <pacha/invoke.h>
#include <pachaos/start.h>

#define INPUT(x) &(x), sizeof(x)
#define OUTPUT(x) &(x), sizeof(x)
#define EMPTY 0, 0

enum { PAGE_BYTES = 4096 };

/* muslは負のerrnoを受け取り、公開関数の出口でTLSに書く。
 * TLS自体を作る段階でも通るため、ここではerrnoに触れない。 */
static long result(long status)
{
    if (status >= 0) return status;
    switch (status) {
    case PACHA_INVALID: return -EINVAL;
    case PACHA_BAD_FD: return -EBADF;
    case PACHA_DENIED: return -EACCES;
    case PACHA_QUOTA: case PACHA_NO_MEMORY: return -ENOMEM;
    case PACHA_AGAIN: return -EAGAIN;
    case PACHA_TIMEOUT: return -ETIMEDOUT;
    case PACHA_CANCELLED: return -ECANCELED;
    case PACHA_CLOSED: return -EPIPE;
    case PACHA_BUSY: return -EBUSY;
    case PACHA_FAULT: return -EFAULT;
    case PACHA_LIMIT: return -EOVERFLOW;
    default: return -EIO;
    }
}

int __set_thread_area(void *base)
{
    struct pacha_tls tls = {(uintptr_t)base, 0};
    return result(pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_TLS, PACHA_NO_FD, INPUT(tls), EMPTY));
}

static long close_fd(int fd)
{
    return result(pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, EMPTY, EMPTY));
}

/* stdioのwritevは未送信の末尾を再試行する。1回分の接頭部だけを渡せば
 * 長い行でも確保や連結コピーなしで、実際に書いたバイト数を返せる。 */
static long transfer(int fd, unsigned op, const struct iovec *iov, long count)
{
    if (count < 0 || count > 1024) return -EINVAL;
    if (count && !iov) return -EFAULT;
    struct pacha_range ranges[PACHA_BATCH];
    unsigned used = 0;
    size_t left = PACHA_IO_BYTES;
    for (long i = 0; i < count && left && used < PACHA_BATCH; ++i) {
        size_t n = iov[i].iov_len;
        if (!n) continue;
        if (n > left) n = left;
        ranges[used++] = (struct pacha_range){(uintptr_t)iov[i].iov_base, n};
        left -= n;
    }
    struct pacha_list list = {used ? (uintptr_t)ranges : 0, used};
    long rc = pacha_invoke(PACHA_SYS_IO, op, fd, INPUT(list), EMPTY);
    if (op == PACHA_IO_READ && rc == PACHA_CLOSED) return 0;
    return result(rc);
}

static unsigned access_bits(long prot)
{
    /* x86の書込み・実行可能ページには読取りも必要。 */
    unsigned bits = prot ? PACHA_VM_READ : 0;
    if (prot & PROT_WRITE) bits |= PACHA_VM_WRITE;
    if (prot & PROT_EXEC) bits |= PACHA_VM_EXEC;
    return bits;
}

static long anonymous_map(uint64_t addr, uint64_t bytes, long prot, long flags, long offset)
{
    if (!(flags & MAP_ANONYMOUS)) return -ENOSYS;
    if (offset || !bytes || (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC))) return -EINVAL;
    if ((flags & MAP_TYPE) != MAP_PRIVATE && (flags & MAP_TYPE) != MAP_SHARED) return -EINVAL;
    if (flags & ~(MAP_TYPE | MAP_ANONYMOUS | MAP_FIXED | MAP_FIXED_NOREPLACE |
                  MAP_NORESERVE | MAP_STACK)) return -EOPNOTSUPP;

    unsigned mode = PACHA_HINT;
    if (flags & MAP_FIXED_NOREPLACE) mode = PACHA_FIXED;
    else if (flags & MAP_FIXED) mode = PACHA_REPLACE;
    if (mode == PACHA_HINT) addr -= addr % PAGE_BYTES;
    struct pacha_mapping region = {
        .address = addr, .bytes = bytes, .protection = access_bits(prot),
        .ceiling = PACHA_VM_READ | PACHA_VM_WRITE | PACHA_VM_EXEC,
        .placement = mode, .private_copy = !!(flags & MAP_PRIVATE), .source = PACHA_NO_FD,
    };
    /* 共有匿名領域は複製後も同じMemoryを指す。写像が参照を保持するので
     * 作成に使ったFDは成否にかかわらずここで返す。 */
    if (!region.private_copy) {
        struct pacha_alloc a = {{PACHA_NO_FD, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_MAP_EXEC}, bytes};
        long fd = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, PACHA_NO_FD, INPUT(a), EMPTY);
        if (fd < 0) return result(fd);
        region.source = fd;
    }
    struct pacha_list list = {(uintptr_t)&region, 1};
    uint64_t address;
    long rc = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, PACHA_LIBC_SELF, INPUT(list), OUTPUT(address));
    if (region.source >= 0) close_fd(region.source);
    if (mode == PACHA_FIXED && rc == PACHA_BUSY) return -EEXIST;
    return rc < 0 ? result(rc) : (long)address;
}

static long pages(uint64_t bytes)
{
    if (bytes > INT64_MAX - (PAGE_BYTES - 1)) return -ENOMEM;
    return (bytes + PAGE_BYTES - 1) & -(uint64_t)PAGE_BYTES;
}

/* FileDを使う実行ファイルだけが接続処理をリンクする。起動前のmallocや
 * 標準入出力はファイルサーバーがいない段階でも利用できる。 */
__attribute__((__weak__)) int __pachaos_files(long, long, long, long, long, long, long, long *);

long __pachaos_native_syscall(long n, long a, long b, long c, long d, long e, long f)
{
    long value;
    if (__pachaos_files && __pachaos_files(n, a, b, c, d, e, f, &value)) return value;
    switch (n) {
    case SYS_set_tid_address: case SYS_gettid: case SYS_getpid: {
        struct pacha_ids ids;
        long rc = pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_SELF, PACHA_NO_FD, EMPTY, OUTPUT(ids));
        if (rc < 0) return result(rc);
        return n == SYS_getpid ? ids.task : ids.thread;
    }
    case SYS_read: case SYS_write: {
        struct iovec v = {(void *)b, c};
        return transfer(a, n == SYS_write ? PACHA_IO_WRITE : PACHA_IO_READ, &v, 1);
    }
    case SYS_readv: case SYS_writev:
        return transfer(a, n == SYS_writev ? PACHA_IO_WRITE : PACHA_IO_READ, (void *)b, c);
    case SYS_close: return close_fd(a);
    case SYS_ioctl: return -ENOTTY;
    case SYS_lseek: return -ESPIPE;
    case SYS_brk:
        /* 連続したヒープを予約しない。muslのmallocngはbrkの伸長に失敗すると
         * メタデータも保護ページ付きの匿名mmapから確保する。 */
        return 0;
    case SYS_mmap: case SYS_munmap: case SYS_mprotect: {
        long size = pages(b);
        if (size < 0) return size;
        if (n == SYS_mmap) return anonymous_map(a, size, c, d, f);
        struct pacha_range range = {a, size};
        if (n == SYS_munmap)
            return result(pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, PACHA_LIBC_SELF, INPUT(range), EMPTY));
        if (c & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;
        struct pacha_protect protect = {range, access_bits(c), 0};
        long rc = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_PROTECT, PACHA_LIBC_SELF,
                               INPUT(protect), EMPTY);
        /* mprotectでは範囲内の未写像ページをENOMEMとして報告する。 */
        return rc == PACHA_FAULT ? -ENOMEM : result(rc);
    }
    case SYS_exit: case SYS_exit_group: {
        _Alignas(8) struct pacha_reason reason = {a, 0};
        if (n == SYS_exit_group)
            return result(pacha_invoke(PACHA_SYS_TASK, PACHA_TASK_EXIT, PACHA_NO_FD, INPUT(reason), EMPTY));
        return result(pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_EXIT, PACHA_NO_FD, INPUT(reason), EMPTY));
    }
    default: return -ENOSYS;
    }
}
