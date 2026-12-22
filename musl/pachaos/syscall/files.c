#define _GNU_SOURCE
#include "file_io.h"
#include "../../../userland/filed/include/filed/session.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>

/* 表の参照を外した後も進行中の操作が端点を保持する。表のロックは
 * IPCや共有窓の待機には使わない。dupした端点には独立した窓がある。 */
struct descriptor {
    struct open_file file;
    pthread_mutex_t window;
    size_t refs;
    int closing, bound;
};
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static struct descriptor **files;
static size_t capacity;
static unsigned creation_mask = 0022;

/* LPR がシステムコールの排他を保持して呼ぶ。旧接続を残さず、開いて
 * いるファイルだけは以降、ファイル専用の端点を使う。 */
void __pacha_files_rebind(int port, unsigned mask)
{
    extern void __pacha_files_disconnect(void);
    __pacha_files_disconnect();
    pthread_mutex_lock(&table_lock);
    for (size_t i = 0; i < capacity; ++i)
        if (files[i]) files[i]->bound = 1;
    pacha_sys_fd_close(__pacha_files_port);
    __pacha_files_port = port;
    creation_mask = mask;
    pthread_mutex_unlock(&table_lock);
}

static long descriptor_io(struct open_file *file, kb2_fs_request_t q, const void *payload,
                          size_t bytes, void *output, size_t capacity)
{
    /* file は descriptor の先頭メンバー。呼出側が窓の排他を保持する。 */
    struct descriptor *d = (void *)file;
    if (!d->bound) return __pacha_exchange(q, payload, bytes, output, capacity);
    q.generation = q.sequence = 1;
    kb2_fs_response_t reply;
    int rc = file_exchange(file, &q, payload, bytes, &reply);
    if (rc) return rc;
    if (reply.result < 0) return reply.result;
    if (reply.data_length > capacity || (output && reply.data_length !=
        (q.opcode == KB2_FILESYSTEM_OP_STATFS ? capacity : (uint64_t)reply.result)))
        return -EPROTO;
    if (reply.data_length)
        memcpy(output, file->window + KB2_FILESYSTEM_RESPONSE_SIZE, reply.data_length);
    return reply.result;
}

/* closeから最後の参照解放までの間も、同じ番号に対する二度目のcloseを
 * 生のカーネルFD操作に流さない。 */
static struct descriptor *acquire(int fd, int closing, int *retired)
{
    pthread_mutex_lock(&table_lock);
    struct descriptor *d = (unsigned)fd < capacity ? files[fd] : NULL;
    if (d && d->closing) {
        if (retired) *retired = 1;
        d = NULL;
    }
    if (d) {
        if (closing)
            d->closing = 1;
        else
            ++d->refs;
    }
    pthread_mutex_unlock(&table_lock);
    return d;
}

static int release(struct descriptor *d)
{
    pthread_mutex_lock(&table_lock);
    int last = !--d->refs;
    pthread_mutex_unlock(&table_lock);
    if (!last) return 0;
    int fd = d->file.fd;
    int rc = file_close(&d->file);
    pthread_mutex_lock(&table_lock);
    /* close直後に同じ番号が再発行された場合は新しい登録を残す。 */
    if (files[fd] == d) files[fd] = NULL;
    pthread_mutex_unlock(&table_lock);
    pthread_mutex_destroy(&d->window);
    free(d);
    return rc;
}

static long remember(struct open_file f, int bound)
{
    struct descriptor *d = calloc(1, sizeof *d);
    if (!d) goto failed;
    d->file = f;
    d->bound = bound;
    d->refs = 1;
    pthread_mutex_init(&d->window, NULL);
    pthread_mutex_lock(&table_lock);
    if ((size_t)f.fd >= capacity) {
        size_t n = capacity ? capacity : 16;
        while (n <= (size_t)f.fd)
            n *= 2;
        struct descriptor **next = realloc(files, n * sizeof *files);
        if (!next) {
            pthread_mutex_unlock(&table_lock);
            pthread_mutex_destroy(&d->window);
            free(d);
            goto failed;
        }
        memset(next + capacity, 0, (n - capacity) * sizeof *next);
        files = next;
        capacity = n;
    }
    files[f.fd] = d;
    pthread_mutex_unlock(&table_lock);
    return f.fd;
failed:
    file_close(&f);
    return -ENOMEM;
}

static int open_path(int dir, const char *path, unsigned flags, unsigned mode,
                     struct open_file *out)
{
    if (!path) return -EFAULT;
    if (!*path) return -ENOENT;
    if (*path == '/') return file_open(__pacha_files_port, path, flags, mode, 0, out);

    /* 作業ディレクトリの初期値はルート。相対openatは親のハンドルを渡す。 */
    if (dir == AT_FDCWD) {
        size_t len = strnlen(path, FILE_PATH_MAX);
        if (len + 2 > FILE_PATH_MAX) return -ENAMETOOLONG;
        char name[FILE_PATH_MAX];
        name[0] = '/';
        memcpy(name + 1, path, len + 1);
        return file_open(__pacha_files_port, name, flags, mode, 0, out);
    }
    struct descriptor *parent = acquire(dir, 0, NULL);
    if (!parent) return -EBADF;
    /* 転送元のハンドル番号を、受信者のディレクトリ番号として解釈しない。 */
    int rc = parent->bound ? -EACCES :
        file_openat(__pacha_files_port, parent->file.handle, path, flags, mode, 0, out);
    release(parent);
    return rc;
}

static long attributes(struct open_file *file, struct stat *st)
{
    struct file_info info;
    long rc = file_call(file, (struct file_request){.op = FILE_STAT}, &info);
    if (!rc)
        *st = (struct stat){.st_ino = info.inode,
                            .st_size = info.size,
                            .st_mode = info.mode,
                            .st_nlink = info.links,
                            .st_uid = info.uid,
                            .st_gid = info.gid,
                            .st_blocks = info.blocks,
                            .st_blksize = info.block_size};
    return rc;
}

/* 2 パス操作ではそれぞれの親を送信完了まで保持する。symlink の
 * リンク先だけは解決せず、相対表記を含めてそのまま格納する。 */
struct path_args {
    char bytes[2 * FILE_PATH_MAX + KB2_FILESYSTEM_TIMES_SIZE];
    size_t used;
    struct descriptor *parent[2];
};

static int encode_path(struct path_args *args, kb2_fs_request_t *q, unsigned index,
                       int dir, const char *path)
{
    int literal = !index && q->opcode == KB2_FILESYSTEM_OP_SYMLINKAT;
    int relative = !literal && (!path || *path != '/');
    if (relative && dir != AT_FDCWD) {
        struct descriptor *d = args->parent[index] = acquire(dir, 0, NULL);
        if (!d) return -EBADF;
        if (d->bound) return -EACCES;
        if (index && q->opcode != KB2_FILESYSTEM_OP_SYMLINKAT) q->second_handle = d->file.handle;
        else q->handle = d->file.handle;
    }
    if (!path || !*path) return q->flags & AT_EMPTY_PATH ||
        (!path && q->opcode == KB2_FILESYSTEM_OP_UTIMENSAT) ? 0 : -ENOENT;
    size_t root = relative && dir == AT_FDCWD;
    size_t n = root + strnlen(path, FILE_PATH_MAX) + 1;
    if (n > FILE_PATH_MAX) return -ENAMETOOLONG;
    kb2_fs_span_t span = {KB2_FILESYSTEM_REQUEST_SIZE + args->used, n};
    if (index) q->second_path = span;
    else q->path = span;
    if (root) args->bytes[args->used] = '/';
    memcpy(args->bytes + args->used + root, path, n - root);
    args->used += n;
    return 0;
}

static long path_exchange(kb2_fs_request_t q, int dir, const char *path, int other,
                          const char *target, const void *times, void *output, size_t capacity)
{
    struct path_args args = {.used = 0};
    q.umask = creation_mask;
    long rc = encode_path(&args, &q, 0, dir, path);
    if (!rc && target) rc = encode_path(&args, &q, 1, other, target);
    if (!rc && times) {
        q.data = (kb2_fs_span_t){KB2_FILESYSTEM_REQUEST_SIZE + args.used, KB2_FILESYSTEM_TIMES_SIZE};
        memcpy(args.bytes + args.used, times, KB2_FILESYSTEM_TIMES_SIZE);
        args.used += KB2_FILESYSTEM_TIMES_SIZE;
    }
    if (!rc) rc = __pacha_exchange(q, args.bytes, args.used, output, capacity);
    for (unsigned i = 0; i < 2; ++i)
        if (args.parent[i]) release(args.parent[i]);
    return rc;
}

static long path_request(unsigned op, int dir, const char *path, unsigned flags, unsigned mode)
{
    kb2_fs_request_t q = {.opcode = op, .flags = flags, .mode = mode};
    return path_exchange(q, dir, path, AT_FDCWD, NULL, NULL, NULL, 0);
}

static long read_link(int dir, const char *path, void *output, size_t capacity)
{
    if (!capacity) return -EINVAL;
    if (!output) return -EFAULT;
    if (capacity > FILE_PATH_MAX) capacity = FILE_PATH_MAX;
    kb2_fs_request_t q = {.opcode = KB2_FILESYSTEM_OP_READLINKAT, .length = capacity};
    return path_exchange(q, dir, path, 0, NULL, NULL, output, capacity);
}

static long metadata(long n, int dir, const char *path, long c, long d, long e)
{
    kb2_fs_request_t q = {0};
    const void *times = NULL;
    void *out = NULL;
    switch (n) {
    case SYS_fchmodat:
        q.opcode = KB2_FILESYSTEM_OP_FCHMODAT;
        q.mode = c & 07777;
        q.flags = d;
        break;
    case SYS_fchownat:
        q.opcode = KB2_FILESYSTEM_OP_FCHOWNAT;
        q.uid = (uint32_t)c;
        q.gid = (uint32_t)d;
        q.flags = e;
        break;
    case SYS_utimensat:
        q.opcode = KB2_FILESYSTEM_OP_UTIMENSAT;
        q.flags = d;
        times = (void *)c;
        break;
    case SYS_statx:
        if (!e) return -EFAULT;
        q.opcode = KB2_FILESYSTEM_OP_STATX;
        q.flags = c;
        q.mask = d;
        out = (void *)e;
        break;
    default: return -ENOSYS;
    }
    return path_exchange(q, dir, path, 0, NULL, times, out, out ? KB2_FILESYSTEM_STATX_SIZE : 0);
}

static long transfer(struct open_file *file, unsigned op, void *buf, size_t length, long offset)
{
    if (offset < 0) return -EINVAL;
    if (!length) return 0;
    if (!buf) return -EFAULT;
    int write = op == KB2_FILESYSTEM_OP_WRITE || op == KB2_FILESYSTEM_OP_PWRITE;
    size_t limit = FILE_WINDOW - KB2_FILESYSTEM_REQUEST_SIZE;
    if (length > limit) length = limit;
    kb2_fs_request_t q = {.opcode = op, .handle = file->handle, .offset = offset, .length = length};
    if (write) q.data = (kb2_fs_span_t){KB2_FILESYSTEM_REQUEST_SIZE, length};
    long rc = write ? descriptor_io(file, q, buf, length, NULL, 0)
                    : descriptor_io(file, q, NULL, 0, buf, length);
    return rc > (long)length ? -EPROTO : rc;
}

static long vector_io(struct open_file *file, struct iovec *v, long count, unsigned op)
{
    if (count < 0 || count > 1024) return -EINVAL;
    long total = 0;
    for (long i = 0; i < count; ++i) {
        long n = transfer(file, op, v[i].iov_base, v[i].iov_len, 0);
        if (n < 0) return total ? total : n;
        total += n;
        if ((size_t)n < v[i].iov_len) break;
    }
    return total;
}

static long operate(struct descriptor *d, long n, long a, long b, long c, long fourth, long offset)
{
    struct open_file *file = &d->file;
    kb2_fs_request_t q = {.handle = file->handle};
    switch (n) {
    case SYS_dup: {
        struct open_file copy;
        int rc = file_dup(file, &copy);
        return rc ? rc : remember(copy, d->bound);
    }
    case SYS_read: return transfer(file, KB2_FILESYSTEM_OP_READ, (void *)b, c, 0);
    case SYS_write: return transfer(file, KB2_FILESYSTEM_OP_WRITE, (void *)b, c, 0);
    case SYS_pread64: return transfer(file, KB2_FILESYSTEM_OP_PREAD, (void *)b, c, fourth);
    case SYS_pwrite64: return transfer(file, KB2_FILESYSTEM_OP_PWRITE, (void *)b, c, fourth);
    case SYS_getdents64: return transfer(file, KB2_FILESYSTEM_OP_GETDENTS64, (void *)b, c, 0);
    case SYS_readv: return vector_io(file, (void *)b, c, KB2_FILESYSTEM_OP_READ);
    case SYS_writev: return vector_io(file, (void *)b, c, KB2_FILESYSTEM_OP_WRITE);
    case SYS_fstat: return attributes(file, (void *)b);
    case SYS_fcntl:
        if (b != F_GETFL && b != F_SETFL) return -EOPNOTSUPP;
        q.opcode = KB2_FILESYSTEM_OP_FCNTL;
        q.flags = b;
        q.length = b == F_SETFL ? c : 0;
        break;
    case SYS_lseek:
        q.opcode = KB2_FILESYSTEM_OP_LSEEK;
        q.offset = b;
        q.flags = c;
        break;
    case SYS_fstatfs:
        if (!b) return -EFAULT;
        q.opcode = KB2_FILESYSTEM_OP_STATFS;
        return descriptor_io(file, q, NULL, 0, (void *)b, KB2_FILESYSTEM_STATFS_SIZE);
    case SYS_flock:
        q.opcode = KB2_FILESYSTEM_OP_FLOCK;
        q.flags = b;
        break;
    case SYS_syncfs: q.opcode = KB2_FILESYSTEM_OP_SYNCFS; break;
    case SYS_fallocate:
        q.opcode = KB2_FILESYSTEM_OP_FALLOCATE;
        q.mode = b;
        q.offset = c;
        q.length = fourth;
        break;
    case SYS_fsync:
    case SYS_fdatasync:
        q.opcode = KB2_FILESYSTEM_OP_FSYNC;
        q.flags = n == SYS_fdatasync;
        break;
    case SYS_ftruncate:
        q.opcode = KB2_FILESYSTEM_OP_FTRUNCATE;
        q.offset = b;
        break;
    case SYS_mmap: return __pacha_file_map(file, a, b, c, fourth, offset);
    default: return -ENOSYS;
    }
    return descriptor_io(file, q, NULL, 0, NULL, 0);
}

int __pachaos_files(long n, long a, long b, long c, long d, long e, long f, long *value)
{
    if (__pacha_files_port < 0) return 0;
    /* 古い形式のパス操作を先に *at と同じ引数順にそろえる。 */
    if (n == SYS_open || n == SYS_stat || n == SYS_lstat || n == SYS_mkdir || n == SYS_unlink || n == SYS_rmdir) {
        d = n == SYS_open ? c : n == SYS_lstat ? AT_SYMLINK_NOFOLLOW : 0;
        c = n == SYS_rmdir ? AT_REMOVEDIR : n == SYS_unlink ? 0 : b;
        b = a;
        a = AT_FDCWD;
    }
    struct open_file file;
    switch (n) {
    case SYS_open:
    case SYS_openat: {
        int rc = open_path(a, (void *)b, c, d, &file);
        *value = rc ? rc : remember(file, 0);
        return 1;
    }
    case SYS_stat:
    case SYS_lstat:
    case SYS_newfstatat: {
        if (d == AT_EMPTY_PATH && b && !*(char *)b) {
            n = SYS_fstat;
            b = c;
            break;
        }
        if (d & ~AT_SYMLINK_NOFOLLOW) return 0;
        int flags = O_PATH | (d & AT_SYMLINK_NOFOLLOW ? O_NOFOLLOW : 0);
        int rc = open_path(a, (void *)b, flags, 0, &file);
        *value = rc ? rc : attributes(&file, (void *)c);
        if (!rc) file_close(&file);
        return 1;
    }
    case SYS_readlink:
        *value = read_link(AT_FDCWD, (void *)a, (void *)b, c);
        return 1;
    case SYS_readlinkat:
        *value = read_link(a, (void *)b, (void *)c, d);
        return 1;
    case SYS_access:
        *value = path_request(KB2_FILESYSTEM_OP_FACCESSAT2, AT_FDCWD, (void *)a, 0, b);
        return 1;
    case SYS_faccessat: case SYS_faccessat2:
        *value = path_request(KB2_FILESYSTEM_OP_FACCESSAT2, a, (void *)b,
                              n == SYS_faccessat2 ? d : 0, c);
        return 1;
    case SYS_mkdir:
    case SYS_mkdirat:
        *value = path_request(KB2_FILESYSTEM_OP_MKDIRAT, a, (void *)b, 0, c & 07777);
        return 1;
    case SYS_unlink:
    case SYS_unlinkat:
    case SYS_rmdir:
        *value = path_request(KB2_FILESYSTEM_OP_UNLINKAT, a, (void *)b, c, 0);
        return 1;
    case SYS_rename: case SYS_link: case SYS_symlink:
        d = b;
        b = a;
        a = c = AT_FDCWD;
        e = 0;
        n = n == SYS_rename ? SYS_renameat2 : n == SYS_link ? SYS_linkat : SYS_symlinkat;
        goto two_paths;
    case SYS_symlinkat:
        d = c;
        c = b;
        b = a;
        a = AT_FDCWD;
        e = 0;
        goto two_paths;
    case SYS_renameat: e = 0; /* fall through */
    case SYS_renameat2: case SYS_linkat:
    two_paths: {
        unsigned op = n == SYS_linkat ? KB2_FILESYSTEM_OP_LINKAT :
                      n == SYS_symlinkat ? KB2_FILESYSTEM_OP_SYMLINKAT : KB2_FILESYSTEM_OP_RENAMEAT2;
        kb2_fs_request_t q = {.opcode = op, .flags = e};
        *value = !b || !d ? -EFAULT : path_exchange(q, a, (void *)b, c, (void *)d, NULL, NULL, 0);
        return 1;
    }
    case SYS_fchmod: *value = metadata(SYS_fchmodat, a, NULL, b, AT_EMPTY_PATH, 0); return 1;
    case SYS_fchown: *value = metadata(SYS_fchownat, a, NULL, b, c, AT_EMPTY_PATH); return 1;
    case SYS_chmod: *value = metadata(SYS_fchmodat, AT_FDCWD, (void *)a, b, 0, 0); return 1;
    case SYS_chown: case SYS_lchown:
        *value = metadata(SYS_fchownat, AT_FDCWD, (void *)a, b, c, n == SYS_lchown ? AT_SYMLINK_NOFOLLOW : 0);
        return 1;
    case SYS_fchmodat: case SYS_fchownat: case SYS_statx: case SYS_utimensat:
        *value = metadata(n, a, (void *)b, c, n == SYS_fchmodat ? 0 : d, e);
        return 1;
    case SYS_sync:
        *value = __pacha_exchange((kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_SYNC}, NULL, 0, NULL, 0);
        return 1;
    case SYS_msync: *value = __pacha_sync(a, b, c); return 1;
    case SYS_mmap:
        if (d & MAP_ANONYMOUS) return 0;
        break;
    case SYS_fstat:
    case SYS_read:
    case SYS_write:
    case SYS_readv:
    case SYS_writev:
    case SYS_dup:
    case SYS_close:
    case SYS_lseek:
    case SYS_pread64:
    case SYS_pwrite64:
    case SYS_fcntl:
    case SYS_getdents64:
    case SYS_fsync:
    case SYS_fdatasync: case SYS_flock: case SYS_fallocate: case SYS_syncfs: case SYS_fstatfs:
    case SYS_ftruncate: break;
    default: return 0;
    }
    int retired = 0;
    struct descriptor *desc = acquire(n == SYS_mmap ? e : a, n == SYS_close, &retired);
    if (!desc) {
        if (retired || n == SYS_mmap || n == SYS_fstat || n == SYS_pread64 || n == SYS_pwrite64) {
            *value = -EBADF;
            return 1;
        }
        return 0;
    }
    if (n == SYS_close) {
        *value = release(desc);
    } else {
        pthread_mutex_lock(&desc->window);
        *value = operate(desc, n, a, b, c, d, f);
        pthread_mutex_unlock(&desc->window);
        release(desc);
    }
    return 1;
}

/* 単一Threadでのclone直後専用。もう一方のTaskが同じ端点でI/Oを
 * 続けるため、サーバーへ終了要求を送らずローカル参照だけを破棄する。 */
void __pacha_files_detach(int fd)
{
    struct descriptor *d = acquire(fd, 1, NULL);
    if (!d) return;
    files[fd] = NULL;
    file_unmap(d->file.window);
    pacha_sys_fd_close(fd);
    pthread_mutex_destroy(&d->window);
    free(d);
}

int __pacha_files_export(int fd, struct ipc_inbox *box, uint64_t *handle)
{
    struct descriptor *d = acquire(fd, 0, NULL);
    if (!d) return -EBADF;
    int rc = file_export(&d->file, box, handle);
    release(d);
    return rc;
}

int __pacha_files_import(struct ipc_inbox *box, uint64_t handle, int peek)
{
    struct open_file file;
    int rc = file_import(box, &file);
    if (rc) return rc;
    /* 送信者と受信者の資格情報が異なり得る。操作は受け取った端点に限定する。 */
    file.handle = handle;
    if (peek) {
        /* キュー上の端点に FILE_CLOSE を送ると本受信が壊れる。
         * 覗き見用の端点だけを複製し、借りた FD と窓はローカルで外す。 */
        struct open_file copy;
        rc = file_dup(&file, &copy);
        file_unmap(file.window);
        pacha_sys_fd_close(file.fd);
        if (rc) return rc;
        file = copy;
    }
    return remember(file, 1);
}
