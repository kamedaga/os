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
#include <sys/sysmacros.h>
#include <sys/uio.h>

/* 表の参照を外した後も進行中の操作が端点を保持する。表のロックは
 * IPCや共有窓の待機には使わない。dupした端点には独立した窓がある。 */
struct descriptor {
    struct open_file file;
    pthread_mutex_t window;
    size_t refs;
    int closing;
    int key;
    uint64_t owner;
};
enum { VIRTUAL_FD_BASE = 0x100000 };
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static struct descriptor **files;
static size_t capacity;
static struct descriptor **vfiles;
static size_t vcapacity;
static unsigned creation_mask = 0022;

/* LPR のシステムコール排他区間内で切り替える。FD 番号は再利用されるため、
 * Direct Queue に送れるハンドルかどうかは接続ごとの通し番号で判定する。 */
static uint64_t current_owner = 1;
static int use_shared_mask;

static int materialize(struct descriptor *d)
{
    if (d->file.fd >= 0) return 0;
    struct open_file f;
    int rc = file_adopt(__pacha_files_port, d->file.handle, &f);
    if (!rc) d->file = f;
    return rc;
}

static int release(struct descriptor *d);

/* 監督 Task は資格情報の変更と同時に旧登録を失効させる。
 * 軽量ハンドルはその前に file_rebind 可能な端点へ移す。 */
int __pacha_files_prepare_change(void)
{
    pthread_mutex_lock(&table_lock);
    for (size_t i = 0; i < vcapacity; ++i) {
        struct descriptor *d = vfiles[i];
        if (!d || d->closing || d->owner != current_owner || d->file.fd >= 0) continue;
        ++d->refs;
        pthread_mutex_unlock(&table_lock);
        pthread_mutex_lock(&d->window);
        int error = materialize(d);
        pthread_mutex_unlock(&d->window);
        release(d);
        if (error) return error;
        pthread_mutex_lock(&table_lock);
    }
    pthread_mutex_unlock(&table_lock);
    return 0;
}

void __pacha_files_select(int port, uint64_t owner, unsigned mask)
{
    extern void __pacha_files_disconnect(void);
    if (current_owner != owner) {
        /* スレッド切替では旧登録がまだ有効な間に引き継ぐ。 */
        if (__pacha_files_prepare_change()) _Exit(126);
        __pacha_files_disconnect();
        __pacha_files_port = port;
        current_owner = owner;
    }
    creation_mask = mask;
    use_shared_mask = 1;
}

/* 読み書きと dirfd の解決は、呼出スレッドの資格情報で行う。
 * 未使用の FD にはコストをかけず、次の操作時に同じ struct file を移す。 */
static int bind_current(struct descriptor *descriptor)
{
    if (!use_shared_mask || descriptor->owner == current_owner) {
        return 0;
    }

    if (descriptor->file.fd < 0) {
        return -EACCES;
    }

    int error = file_rebind(&descriptor->file, __pacha_files_port);
    if (error) {
        return error;
    }

    descriptor->owner = current_owner;
    return 0;
}

static long descriptor_io(struct open_file *file, kb2_fs_request_t q, const void *payload,
                          size_t bytes, void *output, size_t capacity)
{
    /* file は descriptor の先頭メンバー。呼出側が窓の排他を保持する。 */
    struct descriptor *d = (void *)file;
    if (d->owner == current_owner) return __pacha_exchange(q, payload, bytes, output, capacity);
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
    struct descriptor *d = NULL;
    if (fd >= VIRTUAL_FD_BASE) {
        size_t idx = (size_t)(fd - VIRTUAL_FD_BASE);
        if (idx < vcapacity) d = vfiles[idx];
    } else if ((unsigned)fd < capacity) {
        d = files[fd];
    }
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
    int key = d->key;
    int rc;
    if (d->file.fd >= 0) {
        rc = file_close(&d->file);
    } else {
        rc = (int)__pacha_exchange(
            (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_CLOSE, .handle = d->file.handle},
            NULL, 0, NULL, 0);
    }
    pthread_mutex_lock(&table_lock);
    /* close直後に同じ番号が再発行された場合は新しい登録を残す。 */
    if (key >= VIRTUAL_FD_BASE) {
        size_t idx = (size_t)(key - VIRTUAL_FD_BASE);
        if (idx < vcapacity && vfiles[idx] == d) vfiles[idx] = NULL;
    } else if ((unsigned)key < capacity && files[key] == d) {
        files[key] = NULL;
    }
    pthread_mutex_unlock(&table_lock);
    pthread_mutex_destroy(&d->window);
    free(d);
    return rc;
}

static long remember(struct open_file f, uint64_t owner)
{
    struct descriptor *d = calloc(1, sizeof *d);
    if (!d) goto failed;
    d->file = f;
    d->key = f.fd;
    d->owner = owner;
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

static long remember_virtual(uint64_t handle, uint64_t owner)
{
    struct descriptor *d = calloc(1, sizeof *d);
    if (!d) goto failed;
    d->file = (struct open_file){.fd = PACHA_NO_FD, .handle = handle};
    d->owner = owner;
    d->refs = 1;
    pthread_mutex_init(&d->window, NULL);
    pthread_mutex_lock(&table_lock);
    size_t idx = vcapacity;
    for (size_t i = 0; i < vcapacity; ++i) {
        if (!vfiles[i]) { idx = i; break; }
    }
    if (idx == vcapacity) {
        size_t n = vcapacity ? vcapacity * 2 : 32;
        struct descriptor **next = realloc(vfiles, n * sizeof *vfiles);
        if (!next) {
            pthread_mutex_unlock(&table_lock);
            pthread_mutex_destroy(&d->window);
            free(d);
            goto failed;
        }
        memset(next + vcapacity, 0, (n - vcapacity) * sizeof *next);
        vfiles = next;
        vcapacity = n;
    }
    d->key = VIRTUAL_FD_BASE + (int)idx;
    vfiles[idx] = d;
    pthread_mutex_unlock(&table_lock);
    return d->key;
failed:
    (void)__pacha_exchange(
        (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_CLOSE, .handle = handle},
        NULL, 0, NULL, 0);
    return -ENOMEM;
}

static long open_path_direct(int dir, const char *path, unsigned flags, unsigned mode)
{
    if (!path) return -EFAULT;
    if (!*path) return -ENOENT;
    if (flags & O_PATH) {
        flags &= O_PATH | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY;
        mode = 0;
    }
    size_t n = strnlen(path, FILE_PATH_MAX);
    if (n == FILE_PATH_MAX) return -ENAMETOOLONG;

    uint64_t dir_handle = 0;
    struct descriptor *parent = NULL;
    char prefixed[FILE_PATH_MAX];
    const char *send_path = path;
    size_t send_len = n + 1;

    if (*path != '/') {
        if (dir == AT_FDCWD) {
            if (n + 2 > FILE_PATH_MAX) return -ENAMETOOLONG;
            prefixed[0] = '/';
            memcpy(prefixed + 1, path, n + 1);
            send_path = prefixed;
            send_len = n + 2;
        } else {
            parent = acquire(dir, 0, NULL);
            if (!parent) return -EBADF;
            int rc = bind_current(parent);
            if (!rc && parent->owner != current_owner) rc = -EACCES;
            if (rc) {
                release(parent);
                return rc;
            }
            dir_handle = parent->file.handle;
        }
    }

    kb2_fs_request_t q = {
        .opcode = KB2_FILESYSTEM_OP_OPENAT2,
        .handle = dir_handle,
        .flags = flags,
        .mode = ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) ? (mode & 07777) : 0,
        .umask = creation_mask,
        .path = {KB2_FILESYSTEM_REQUEST_SIZE, send_len},
    };
    uint64_t handle = 0;
    long rc = __pacha_exchange_open(q, send_path, send_len, &handle);
    if (parent) release(parent);
    if (rc < 0) return rc;
    return remember_virtual(handle, current_owner);
}

static int open_path(int dir, const char *path, unsigned flags, unsigned mode,
                     struct open_file *out)
{
    if (!path) return -EFAULT;
    if (!*path) return -ENOENT;
    /* open と openat は O_PATH と無関係なフラグを無視する。
     * FileD の先にある openat2 にそのまま渡すと EINVAL になる。 */
    if (flags & O_PATH) {
        flags &= O_PATH | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY;
        mode = 0;
    }

    /* 既定 ACL のあるディレクトリでは Linux が umask の適用を決める。 */
    unsigned mask = use_shared_mask ? creation_mask : UINT32_MAX;
    if (*path == '/') return file_openat_mask(__pacha_files_port, 0, path, flags, mode, mask, out);

    /* 作業ディレクトリの初期値はルート。相対openatは親のハンドルを渡す。 */
    if (dir == AT_FDCWD) {
        size_t len = strnlen(path, FILE_PATH_MAX);
        if (len + 2 > FILE_PATH_MAX) return -ENAMETOOLONG;
        char name[FILE_PATH_MAX];
        name[0] = '/';
        memcpy(name + 1, path, len + 1);
        return file_openat_mask(__pacha_files_port, 0, name, flags, mode, mask, out);
    }
    struct descriptor *parent = acquire(dir, 0, NULL);
    if (!parent) return -EBADF;
    /* 転送元のハンドル番号を、受信者のディレクトリ番号として解釈しない。 */
    int rc = bind_current(parent);
    if (!rc && parent->owner != current_owner) {
        rc = -EACCES;
    }

    if (!rc) {
        rc = file_openat_mask(__pacha_files_port, parent->file.handle, path,
                              flags, mode, mask, out);
    }

    release(parent);
    return rc;
}

static void stat_from_statx(const uint8_t *x, struct stat *out)
{
    uint32_t blksize, nlink, uid, gid, rmajor, rminor, major, minor;
    uint16_t mode;
    uint64_t ino, size, blocks;
    int64_t atime_s, ctime_s, mtime_s;
    uint32_t atime_ns, ctime_ns, mtime_ns;
    memcpy(&blksize, x + KB2_FILESYSTEM_STATX_BLKSIZE_OFFSET, sizeof blksize);
    memcpy(&nlink, x + KB2_FILESYSTEM_STATX_NLINK_OFFSET, sizeof nlink);
    memcpy(&uid, x + KB2_FILESYSTEM_STATX_UID_OFFSET, sizeof uid);
    memcpy(&gid, x + KB2_FILESYSTEM_STATX_GID_OFFSET, sizeof gid);
    memcpy(&mode, x + KB2_FILESYSTEM_STATX_MODE_OFFSET, sizeof mode);
    memcpy(&ino, x + KB2_FILESYSTEM_STATX_INO_OFFSET, sizeof ino);
    memcpy(&size, x + KB2_FILESYSTEM_STATX_SIZE_OFFSET, sizeof size);
    memcpy(&blocks, x + KB2_FILESYSTEM_STATX_BLOCKS_OFFSET, sizeof blocks);
    memcpy(&atime_s, x + KB2_FILESYSTEM_STATX_ATIME_OFFSET + KB2_FILESYSTEM_STATX_TIMESTAMP_SECONDS_OFFSET, sizeof atime_s);
    memcpy(&atime_ns, x + KB2_FILESYSTEM_STATX_ATIME_OFFSET + KB2_FILESYSTEM_STATX_TIMESTAMP_NANOSECONDS_OFFSET, sizeof atime_ns);
    memcpy(&ctime_s, x + KB2_FILESYSTEM_STATX_CTIME_OFFSET + KB2_FILESYSTEM_STATX_TIMESTAMP_SECONDS_OFFSET, sizeof ctime_s);
    memcpy(&ctime_ns, x + KB2_FILESYSTEM_STATX_CTIME_OFFSET + KB2_FILESYSTEM_STATX_TIMESTAMP_NANOSECONDS_OFFSET, sizeof ctime_ns);
    memcpy(&mtime_s, x + KB2_FILESYSTEM_STATX_MTIME_OFFSET + KB2_FILESYSTEM_STATX_TIMESTAMP_SECONDS_OFFSET, sizeof mtime_s);
    memcpy(&mtime_ns, x + KB2_FILESYSTEM_STATX_MTIME_OFFSET + KB2_FILESYSTEM_STATX_TIMESTAMP_NANOSECONDS_OFFSET, sizeof mtime_ns);
    memcpy(&rmajor, x + KB2_FILESYSTEM_STATX_RDEV_MAJOR_OFFSET, sizeof rmajor);
    memcpy(&rminor, x + KB2_FILESYSTEM_STATX_RDEV_MINOR_OFFSET, sizeof rminor);
    memcpy(&major, x + KB2_FILESYSTEM_STATX_DEV_MAJOR_OFFSET, sizeof major);
    memcpy(&minor, x + KB2_FILESYSTEM_STATX_DEV_MINOR_OFFSET, sizeof minor);
    *out = (struct stat){
        .st_dev = makedev(major, minor),
        .st_ino = ino,
        .st_mode = mode,
        .st_nlink = nlink,
        .st_uid = uid,
        .st_gid = gid,
        .st_rdev = makedev(rmajor, rminor),
        .st_size = (off_t)size,
        .st_blksize = blksize,
        .st_blocks = (blkcnt_t)blocks,
        .st_atim = {atime_s, atime_ns},
        .st_mtim = {mtime_s, mtime_ns},
        .st_ctim = {ctime_s, ctime_ns},
    };
}

static long metadata(long n, int dir, const char *path, long c, long d, long e);

static long stat_direct(int dir, const char *path, int flags, struct stat *out)
{
    if (!path || !out) return -EFAULT;
    uint8_t x[KB2_FILESYSTEM_STATX_SIZE];
    long rc = metadata(SYS_statx, dir, path, flags, 0x7ff, (long)x);
    if (!rc) stat_from_statx(x, out);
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
        int error = bind_current(d);
        if (error) {
            return error;
        }

        if (d->owner != current_owner) {
            return -EACCES;
        }

        if (index && q->opcode != KB2_FILESYSTEM_OP_SYMLINKAT) q->second_handle = d->file.handle;
        else q->handle = d->file.handle;
    }
    if (!path || !*path) {
        /* linkat(fd, "", ..., AT_EMPTY_PATH) names the inode held by fd.
         * FileD uses a zero-length span for a missing path, so send the
         * terminating NUL explicitly. The destination must always be named. */
        if (q->opcode == KB2_FILESYSTEM_OP_LINKAT) {
            if (index || !path || !(q->flags & AT_EMPTY_PATH)) return -ENOENT;
            q->path = (kb2_fs_span_t){KB2_FILESYSTEM_REQUEST_SIZE + args->used, 1};
            args->bytes[args->used++] = 0;
            return 0;
        }
        return q->flags & AT_EMPTY_PATH ||
            (!path && q->opcode == KB2_FILESYSTEM_OP_UTIMENSAT) ? 0 : -ENOENT;
    }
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

static long transfer_once(struct open_file *file, unsigned op, void *buf, size_t length, long offset)
{
    kb2_fs_request_t q = {
        .opcode = op,
        .handle = file->handle,
        .offset = offset,
        .length = length,
    };
    long rc;
    if (op == KB2_FILESYSTEM_OP_WRITE || op == KB2_FILESYSTEM_OP_PWRITE) {
        q.data = (kb2_fs_span_t){KB2_FILESYSTEM_REQUEST_SIZE, length};
        rc = descriptor_io(file, q, buf, length, NULL, 0);
    } else {
        rc = descriptor_io(file, q, NULL, 0, buf, length);
    }
    return rc > (long)length ? -EPROTO : rc;
}

/* 共有窓の境界は呼出側には見せない。実際に短い書き込みが起きた場合や
 * 途中で失敗した場合は、完了した分だけを返す。送信済みの範囲は再送しない。 */
static long transfer(struct open_file *file, unsigned op, void *buf, size_t length, long offset)
{
    if (offset < 0) return -EINVAL;
    if (!length) return 0;
    if (!buf) return -EFAULT;
    if (length > INT64_MAX) return -EINVAL;

    const size_t limit = FILE_WINDOW - KB2_FILESYSTEM_REQUEST_SIZE;
    /* 追加の読み取りは新たにブロックし得る。ディレクトリも一応答ずつ返す。 */
    if (op != KB2_FILESYSTEM_OP_WRITE && op != KB2_FILESYSTEM_OP_PWRITE) {
        /* 同じ資格情報の専用キューでは通常端点の共有窓を経由しない。 */
        size_t room = limit;
        if ((op == KB2_FILESYSTEM_OP_READ || op == KB2_FILESYSTEM_OP_PREAD) &&
            ((struct descriptor *)file)->owner == current_owner)
            room = 64 * 1024;
        return transfer_once(file, op, buf, length < room ? length : room, offset);
    }

    size_t done = 0;
    while (done < length) {
        size_t bytes = length - done;
        if (bytes > limit) bytes = limit;

        long n = transfer_once(file, op, (unsigned char *)buf + done, bytes, offset);
        if (n < 0) return done ? (long)done : n;
        done += n;
        if ((size_t)n < bytes) break;

        /* write の位置は VFS が進める。pwrite の位置だけをここで進める。 */
        if (op == KB2_FILESYSTEM_OP_PWRITE) {
            if (n > INT64_MAX - offset) break;
            offset += n;
        }
    }
    return done;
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
        int rc = materialize(d);
        if (rc) return rc;
        struct open_file copy;
        rc = file_dup(file, &copy);
        return rc ? rc : remember(copy, d->owner);
    }
    case SYS_read: return transfer(file, KB2_FILESYSTEM_OP_READ, (void *)b, c, 0);
    case SYS_write: return transfer(file, KB2_FILESYSTEM_OP_WRITE, (void *)b, c, 0);
    case SYS_pread64: return transfer(file, KB2_FILESYSTEM_OP_PREAD, (void *)b, c, fourth);
    case SYS_pwrite64: return transfer(file, KB2_FILESYSTEM_OP_PWRITE, (void *)b, c, fourth);
    case SYS_getdents64: return transfer(file, KB2_FILESYSTEM_OP_GETDENTS64, (void *)b, c, 0);
    case SYS_readv: return vector_io(file, (void *)b, c, KB2_FILESYSTEM_OP_READ);
    case SYS_writev: return vector_io(file, (void *)b, c, KB2_FILESYSTEM_OP_WRITE);
    case SYS_fstat: {
        if (!b) return -EFAULT;
        if (d->owner == current_owner) {
            uint8_t x[KB2_FILESYSTEM_STATX_SIZE];
            q.opcode = KB2_FILESYSTEM_OP_STATX;
            q.flags = AT_EMPTY_PATH;
            q.mask = 0x7ff;
            long rc = descriptor_io(file, q, NULL, 0, x, sizeof x);
            if (!rc) stat_from_statx(x, (struct stat *)b);
            return rc;
        }
        int rc = materialize(d);
        return rc ? rc : attributes(file, (void *)b);
    }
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
    case SYS_mmap: {
        if (d->file.fd < 0 && d->owner == current_owner && (fourth & MAP_TYPE) == MAP_PRIVATE)
            return __pacha_file_map_handle(__pacha_files_port, d->file.handle, a, b, c, fourth, offset);
        int rc = materialize(d);
        return rc ? rc : __pacha_file_map(file, a, b, c, fourth, offset);
    }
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
        if (use_shared_mask) {
            long fd = open_path_direct(a, (void *)b, c, d);
            if (fd != -ENOTSUP) {
                *value = fd;
                return 1;
            }
        }
        int rc = open_path(a, (void *)b, c, d, &file);
        *value = rc ? rc : remember(file, current_owner);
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
        *value = stat_direct(a, (const char *)b, d, (struct stat *)c);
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
    } else if ((n == SYS_pread64 || n == SYS_pwrite64) &&
               desc->file.fd < 0 && desc->owner == current_owner) {
        /* 軽量仮想 FD のオフセット明示 I/O は共有窓を使わずスレッド別
         * Direct Queue へ直接流せるため、FD 単位の窓ロックを省く。 */
        *value = operate(desc, n, a, b, c, d, f);
        release(desc);
    } else {
        pthread_mutex_lock(&desc->window);
        *value = bind_current(desc);
        if (!*value) {
            *value = operate(desc, n, a, b, c, d, f);
        }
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
    if (fd >= VIRTUAL_FD_BASE) {
        size_t idx = (size_t)(fd - VIRTUAL_FD_BASE);
        if (idx < vcapacity && vfiles[idx] == d) vfiles[idx] = NULL;
    } else if ((unsigned)fd < capacity && files[fd] == d) {
        files[fd] = NULL;
    }
    if (d->file.fd >= 0) {
        file_unmap(d->file.window);
        pacha_sys_fd_close(d->file.fd);
    }
    pthread_mutex_destroy(&d->window);
    free(d);
}

/* 呼出しの間だけ現在の登録でハンドルを固定する。 */
int __pacha_file_handle(int fd, uint64_t *handle)
{
    struct descriptor *file = acquire(fd, 0, NULL);
    if (!file) {
        return -EBADF;
    }

    int error = bind_current(file);
    if (!error) {
        *handle = file->file.handle;
    }

    release(file);
    return error;
}

int __pacha_files_offer(int fd, struct file_ticket *ticket)
{
    struct descriptor *d = acquire(fd, 0, NULL);
    if (!d) {
        return -EBADF;
    }

    pthread_mutex_lock(&d->window);
    int error = materialize(d);
    if (!error) {
        struct file_request request = {.op = FILE_OFFER};
        error = file_call(&d->file, request, NULL);
        if (!error) {
            memcpy(ticket, d->file.window, sizeof *ticket);
        }
    }

    pthread_mutex_unlock(&d->window);
    release(d);
    return error;
}

int __pacha_files_export(int fd, struct ipc_inbox *box, uint64_t *handle)
{
    struct descriptor *d = acquire(fd, 0, NULL);
    if (!d) return -EBADF;
    int rc = bind_current(d);
    if (!rc) {
        pthread_mutex_lock(&d->window);
        rc = materialize(d);
        if (!rc) {
            rc = file_export(&d->file, box, handle);
        }
        pthread_mutex_unlock(&d->window);
    }
    release(d);
    return rc;
}

static int import_file(struct ipc_inbox *box, uint64_t handle, int peek, uint64_t owner)
{
    struct open_file file;
    int rc = file_import(box, &file);
    if (rc) return rc;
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
    return remember(file, owner);
}

int __pacha_files_import(struct ipc_inbox *box, uint64_t handle, int peek)
{
    /* SCM_RIGHTS の送信者と受信者は別の登録を使い得る。 */
    return import_file(box, handle, peek, 0);
}

/* FileD が受信側の登録へ複製した端点だけが対象。 */
int __pacha_files_inherit(struct ipc_inbox *box, uint64_t handle, uint64_t owner)
{
    return import_file(box, handle, 0, owner);
}

/* ハンドルの再登録と実行許可の照会を同じ窓の排他内で行う。 */
int __pacha_file_code(int fd, long offset, size_t length)
{
    struct descriptor *d = acquire(fd, 0, NULL);
    if (!d)
        return -EBADF;

    pthread_mutex_lock(&d->window);
    int rc = bind_current(d);
    if (!rc && d->file.fd < 0 && d->owner == current_owner)
        rc = file_code_handle(__pacha_files_port, d->file.handle, offset, length);
    else {
        if (!rc)
            rc = materialize(d);
        if (!rc)
            rc = file_code(&d->file, offset, length);
    }
    pthread_mutex_unlock(&d->window);
    release(d);
    return rc;
}
