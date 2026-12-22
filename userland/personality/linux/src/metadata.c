#define _GNU_SOURCE
#include "virtual.h"
#include <fcntl.h>
#include <string.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* x86_64 の statx。仮想ノードでは取得できたフィールドだけを返す。 */
struct stamp { int64_t sec; uint32_t nsec, reserved; };
struct statx_result {
    uint32_t mask, block_size;
    uint64_t attributes;
    uint32_t links, uid, gid;
    uint16_t mode, pad;
    uint64_t inode, size, blocks, attributes_mask;
    struct stamp atime, btime, ctime, mtime;
    uint32_t rmajor, rminor, major, minor;
    uint64_t rest[14];
};
_Static_assert(sizeof(struct statx_result) == 256, "Invalid statx layout");
_Static_assert(sizeof(struct statfs) == 120, "Invalid statfs layout");

struct path {
    char full[4096];
    const char *name;
    int dir;
};

/* 仮想ツリーの書換えは LPR で拒否する。native の dirfd はそのまま
 * FileD へ渡し、リネーム済みのディレクトリも正しい基準で解決する。 */
static int translate(struct path *out, int dir, const char *name)
{
    if (!name) return -EFAULT;
    int rc = resolve_path(dir, name, out->full);
    if (rc) return rc;
    if (*name == '/' || dir == AT_FDCWD) {
        out->dir = AT_FDCWD;
        out->name = *name && *name != '/' && working_directory()[1] ? out->full : name;
    } else {
        out->dir = native_file(dir);
        if (out->dir < 3) return -EBADF;
        out->name = name;
    }
    return 0;
}

static long two_paths(registers *r)
{
    int n = r->rax;
    int plain = n == SYS_link || n == SYS_symlink || n == SYS_rename;
    int symlink = n == SYS_symlink || n == SYS_symlinkat;
    struct path from, to;
    const char *first = (void *)(plain || symlink ? r->rdi : r->rsi);
    const char *second = (void *)(plain ? r->rsi : symlink ? r->rdx : r->r10);
    if (!first || !second) return -EFAULT;
    int dest = plain ? AT_FDCWD : symlink ? (int)r->rsi : (int)r->rdx;
    int rc = translate(&to, dest, second);
    if (rc) return rc < 0 ? rc : -EROFS;
    if (symlink)
        return __pachaos_native_syscall(SYS_symlinkat, (long)first, to.dir, (long)to.name, 0, 0, 0);
    rc = translate(&from, plain ? AT_FDCWD : (int)r->rdi, first);
    if (rc) return rc < 0 ? rc : -EROFS;
    long flags = n == SYS_linkat || n == SYS_renameat2 ? r->r8 : 0;
    int op = n == SYS_link || n == SYS_linkat ? SYS_linkat : SYS_renameat2;
    return __pachaos_native_syscall(op, from.dir, (long)from.name, to.dir, (long)to.name, flags, 0);
}

static long synthetic_statx(int dir, const char *name, int flags, struct statx_result *out)
{
    struct stat st;
    registers r = {.rax = SYS_newfstatat, .rdi = dir, .rsi = (uintptr_t)name,
                   .rdx = (uintptr_t)&st, .r10 = flags & (AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)};
    long rc = file_call_linux(&r);
    if (rc) return rc;
    *out = (struct statx_result){
        .mask = 0x71f, .block_size = st.st_blksize, .links = st.st_nlink, .uid = st.st_uid,
        .gid = st.st_gid, .mode = st.st_mode, .inode = st.st_ino, .size = st.st_size,
        .blocks = st.st_blocks, .rmajor = major(st.st_rdev), .rminor = minor(st.st_rdev),
        .major = major(st.st_dev), .minor = minor(st.st_dev)
    };
    return 0;
}

long metadata_call(registers *r)
{
    int n = r->rax;
    switch (n) {
    case SYS_link: case SYS_linkat: case SYS_symlink: case SYS_symlinkat:
    case SYS_rename: case SYS_renameat: case SYS_renameat2: return two_paths(r);
    case SYS_sync: return __pachaos_native_syscall(n, 0, 0, 0, 0, 0, 0);
    }
    int plain = n == SYS_chmod || n == SYS_chown || n == SYS_lchown;
    int dir = plain ? AT_FDCWD : (int)r->rdi;
    const char *name = (void *)(plain ? r->rdi : r->rsi);
    if (!name && n == SYS_utimensat) {
        int fd = native_file(dir);
        if (fd < 3) return -EBADF;
        return __pachaos_native_syscall(n, fd, 0, r->rdx, r->r10, 0, 0);
    }
    if (!name) return -EFAULT;
    if (n == SYS_statx) {
        if (!r->r8) return -EFAULT;
        if ((r->r10 & 0x80000000) || (r->rdx & AT_STATX_SYNC_TYPE) == AT_STATX_SYNC_TYPE ||
            (r->rdx & ~(AT_NO_AUTOMOUNT | AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | AT_STATX_SYNC_TYPE)))
            return -EINVAL;
        if (!*name && (r->rdx & AT_EMPTY_PATH) && dir != AT_FDCWD && native_file(dir) < 3)
            return synthetic_statx(dir, name, r->rdx, (void *)r->r8);
    }
    struct path path;
    int rc = translate(&path, dir, name);
    if (rc < 0) return rc;
    if (rc) return n == SYS_statx ? synthetic_statx(dir, name, r->rdx, (void *)r->r8) : -EROFS;
    if (plain) return __pachaos_native_syscall(n, (long)path.name, r->rsi, r->rdx, 0, 0, 0);
    long result = __pachaos_native_syscall(n, path.dir, (long)path.name, r->rdx, r->r10, r->r8, 0);
    if (n == SYS_statx && result == -ENOENT && *name)
        return synthetic_statx(dir, name, r->rdx, (void *)r->r8);
    return result;
}

long path_statfs(const char *path, void *out)
{
    if (!out) return -EFAULT;
    int fd = __pachaos_native_syscall(SYS_open, (long)path, O_PATH | O_CLOEXEC, 0, 0, 0, 0);
    if (fd < 0) return fd;
    long rc = __pachaos_native_syscall(SYS_fstatfs, fd, (long)out, 0, 0, 0, 0);
    __pachaos_native_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
    return rc;
}

/* FileD の簡易属性には時刻がない。通常のファイルとディレクトリは
 * statx と同じ記録を使い、既に転送済みの専用端点だけ従来の照会に戻す。 */
long backing_stat(int dir, const char *path, int flags, struct stat *out)
{
    if (!path || !out) return -EFAULT;
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_NO_AUTOMOUNT)) return -EINVAL;
    struct statx_result x;
    long rc = __pachaos_native_syscall(SYS_statx, dir, (long)path, flags, 0x7ff, (long)&x, 0);
    if (rc == -EACCES && !*path && (flags & AT_EMPTY_PATH))
        return __pachaos_native_syscall(SYS_fstat, dir, (long)out, 0, 0, 0, 0);
    if (rc) return rc;
    *out = (struct stat){
        .st_dev = makedev(x.major, x.minor), .st_ino = x.inode,
        .st_mode = x.mode, .st_nlink = x.links, .st_uid = x.uid, .st_gid = x.gid,
        .st_rdev = makedev(x.rmajor, x.rminor), .st_size = x.size,
        .st_blksize = x.block_size, .st_blocks = x.blocks,
        .st_atim = {x.atime.sec, x.atime.nsec}, .st_mtim = {x.mtime.sec, x.mtime.nsec},
        .st_ctim = {x.ctime.sec, x.ctime.nsec}
    };
    return 0;
}
