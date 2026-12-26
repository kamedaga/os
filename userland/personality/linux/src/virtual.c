#define _GNU_SOURCE
#include "virtual.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <sys/statfs.h>
#include <unistd.h>

void append_bytes(struct virtual_file *v, const void *data, size_t size)
{
    if (v->error || !size) return;
    if (size >= SIZE_MAX - v->size) { v->error = -EOVERFLOW; return; }
    size_t need = v->size + size + 1;
    if (need > v->capacity) {
        size_t capacity = need > v->capacity * 2 ? need : v->capacity * 2;
        char *next = realloc(v->data, capacity);
        if (!next) { v->error = -ENOMEM; return; }
        v->data = next;
        v->capacity = capacity;
    }
    memcpy(v->data + v->size, data, size);
    v->size += size;
    v->data[v->size] = 0;
}

void append_text(struct virtual_file *v, const char *format, ...)
{
    char line[256];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (n < 0) { v->error = -EIO; return; }
    if ((size_t)n < sizeof line) {
        append_bytes(v, line, n);
        return;
    }
    char *full = malloc((size_t)n + 1);
    if (!full) { v->error = -ENOMEM; return; }
    va_start(args, format);
    vsnprintf(full, (size_t)n + 1, format, args);
    va_end(args);
    append_bytes(v, full, n);
    free(full);
}

static uint64_t inode(uint64_t parent, const char *s)
{
    for (; *s; ++s) parent = (parent ^ (unsigned char)*s) * 1099511628211UL;
    return parent | 1;
}

/* Linux x86_64 の getdents64 は可変長。d_off は次のレコード位置。 */
void add_entry(struct virtual_file *v, const char *name, int type)
{
    if (!v->size && strcmp(name, ".")) {
        add_entry(v, ".", DT_DIR);
        add_entry(v, "..", DT_DIR);
    }
    struct dirent entry = {0};
    size_t n = strlen(name) + 1;
    if (n > sizeof entry.d_name) { v->error = -ENAMETOOLONG; return; }
    entry.d_ino = inode(inode(1, v->path), name);
    entry.d_type = type;
    entry.d_reclen = (offsetof(struct dirent, d_name) + n + 7) & ~7UL;
    entry.d_off = v->size + entry.d_reclen;
    memcpy(entry.d_name, name, n);
    append_bytes(v, &entry, entry.d_reclen);
}

void virtual_close(struct virtual_file *v)
{
    if (!v) return;
    free(v->data);
    free(v);
}

static char cwd[4096] = "/";

const char *working_directory(void) { return cwd; }

void restore_cwd(const char *path)
{
    strcpy(cwd, path);
}

static int mounted(const char *path)
{
    /* 名前付きセマフォと共有メモリは FileD 上の共有ファイルとして扱う。 */
    if (!strcmp(path, "/dev/shm") || !strncmp(path, "/dev/shm/", 9)) return 0;
    /* journald のソケットへのリンクはサービスの起動・停止時に作成・削除される。 */
    if (!strcmp(path, "/dev/log")) return 0;
    if (seat_path(path) || (launch_info()->input && input_data_path(path))) return 1;
    if (launch_info()->network && !strcmp(path, "/etc/resolv.conf")) return 1;
    return (!strncmp(path, "/proc", 5) && (!path[5] || path[5] == '/')) ||
           (!strncmp(path, "/dev", 4) && (!path[4] || path[4] == '/')) ||
           (!strncmp(path, "/sys", 4) && (!path[4] || path[4] == '/'));
}

/* native のディレクトリ FD を基準にした相対パスは FileD に任せる。
 * 仮想ディレクトリ内では openat と statat に同じ規則を適用する。 */
int resolve_path(int fd, const char *path, char out[4096])
{
    if (!path) return -EFAULT;
    if (!*path) return 0;
    size_t used = 0;
    int relative = *path != '/' && fd != AT_FDCWD;
    if (*path != '/' && !relative && cwd[1]) {
        used = strlen(cwd);
        memcpy(out, cwd, used);
    }
    if (relative) {
        struct description *s = description_for(fd);
        const char *base = native_file(fd) >= 3 ? file_name(fd) : NULL;
        if (s && s->file) {
            if (!S_ISDIR(s->file->st.st_mode)) return -ENOTDIR;
            base = s->file->path;
        } else if (!base || (strcmp(base, "/") && !mounted(base))) return 0;
        /* / の FD からも proc、dev、sys へ入れる。その他の native な
         * ディレクトリの相対参照は、リネーム後も FileD の FD を使う。 */
        used = !strcmp(base, "/") ? 0 : strlen(base);
        if (used >= 4096) return -ENAMETOOLONG;
        memcpy(out, base, used);
    }
    while (*path) {
        if (*path == '/') { ++path; continue; }
        size_t len = strcspn(path, "/");
        if (len == 2 && !memcmp(path, "..", 2)) {
            while (used && out[--used] != '/') {}
        } else if (len != 1 || *path != '.') {
            if (len > 255 || used + len + 2 > 4096) return -ENAMETOOLONG;
            out[used++] = '/';
            memcpy(out + used, path, len);
            used += len;
        }
        path += len;
    }
    if (!used) out[used++] = '/';
    out[used] = 0;
    if (mounted(out)) return 1;
    return 0;
}

static long open_node(struct virtual_file *v, int flags)
{
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;
    if (v->alias >= 0) return file_alias(v->alias, flags);
    mode_t mode = v->st.st_mode;
    if (S_ISLNK(mode) && !(flags & O_PATH)) return -ELOOP;
    if (flags & O_DIRECTORY && !S_ISDIR(mode)) return -ENOTDIR;
    if (v->device == DEV_TUN && !(flags & O_PATH)) {
        return tunnel_open(flags);
    }
    if (!(flags & O_PATH)) {
        if (v->device == DEV_INPUT) return input_open(v->st.st_rdev - 13 * 256 - 64, flags);
        if (v->device == DEV_PTMX) {
            return terminal_open(LPRS_PTY_MASTER, flags);
        }
        if (v->device == DEV_TTY) {
            return terminal_open(terminal_number(v->path), flags);
        }
    }
    if (!(flags & O_PATH) && (flags & O_ACCMODE) != O_RDONLY && !S_ISCHR(mode) && !v->attr) {
        if (S_ISDIR(mode)) return -EISDIR;
        if (v->oom_pid || v->map_pid) {
            unsigned uid = current_credentials()->user.fs;
            if (uid && uid != v->st.st_uid) return -EACCES;
        } else {
            if (v->device != CGROUP) return -EROFS;
            if (!(mode & 0200) || current_credentials()->user.effective) return -EACCES;
        }
    }
    int fd = install_stream(VIRTUAL, -1, flags);
    if (fd >= 0 && v->device == DEV_DRM && !(flags & O_PATH)) {
        int rc = drm_open(description_for(fd), v->st.st_rdev == 226 * 256);
        if (rc) {
            close_stream(fd);
            return rc;
        }
    }
    if (fd >= 0) {
        struct description *s = description_for(fd);
        s->file = v;
        if (v->mounts) atomic_store(&s->state->mask, mount_generation());
        if (v->hostname) atomic_store(&s->state->mask, session_hostname(NULL));
    }
    return fd;
}

static long filesystem(const char *path, struct statfs *out)
{
    if (!out) return -EFAULT;
    /* Linux の PROC_SUPER_MAGIC、SYSFS_MAGIC、TMPFS_MAGIC。 */
    unsigned long type = path[1] == 'p' ? 0x9fa0 : path[1] == 's' ? 0x62656572 : 0x01021994;
    if (!strcmp(path, SLAVE_DIRECTORY) || !strncmp(path, SLAVE_PREFIX, sizeof SLAVE_PREFIX - 1)) {
        type = 0x1cd1; /* DEVPTS_SUPER_MAGIC */
    }
    if (cgroup_path(path)) type = 0x63677270; /* CGROUP2_SUPER_MAGIC */
    *out = (struct statfs){.f_type = type, .f_bsize = 4096, .f_frsize = 4096, .f_namelen = 255};
    return 0;
}

static long change_directory(const char *path)
{
    if (!path) return -EFAULT;
    if (!*path) return -ENOENT;
    char full[4096];
    int rc = resolve_path(AT_FDCWD, path, full);
    if (rc < 0) return rc;
    struct stat st;
    registers stat = {.rax = SYS_stat, .rdi = (uintptr_t)full, .rsi = (uintptr_t)&st};
    rc = file_call_linux(&stat);
    if (rc) return rc;
    if (!S_ISDIR(st.st_mode)) return -ENOTDIR;
    strcpy(cwd, full);
    return 0;
}

/* /proc と FD の別名はプロセス固有。外部の公開項目は混ぜない。 */
static int published_tree(const char *path)
{
    if (cgroup_path(path)) return 0;
    if (seat_path(path)) return 1;
    /* devpts は Supervisor ごとの一覧。FileD の同名パスで補完しない。 */
    if (!strcmp(path, SLAVE_DIRECTORY) || !strncmp(path, SLAVE_PREFIX, sizeof SLAVE_PREFIX - 1) ||
        !strcmp(path, "/dev/ptmx")) {
        return 0;
    }
    return (!strncmp(path, "/sys", 4) || !strncmp(path, "/dev", 4)) &&
           (!path[4] || path[4] == '/') && strncmp(path, "/dev/fd/", 8);
}

static int listed_node(const struct virtual_file *v, size_t limit, const char *name)
{
    for (size_t pos = 0; pos < limit;) {
        const struct dirent *entry = (const void *)(v->data + pos);
        if (!strcmp(entry->d_name, name)) return 1;
        pos += entry->d_reclen;
    }
    return 0;
}

/* FileD 内の名前はディレクトリごとに一意。組み込み項目との衝突だけを除く。 */
static int merge_directory(struct virtual_file *v)
{
    int fd = __pachaos_native_syscall(SYS_open, (long)v->path,
        O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW, 0, 0, 0, 0);
    if (fd == -ENOENT || fd == -EACCES || fd == -EPERM || fd == -ENOTDIR || fd == -ELOOP)
        return 0;
    if (fd < 0) return fd;
    size_t builtin = v->size;
    const size_t header = offsetof(struct dirent, d_name);
    while (!v->error) {
        _Alignas(8) unsigned char buf[4096];
        long n = __pachaos_native_syscall(SYS_getdents64, fd, (long)buf, sizeof buf, 0, 0, 0);
        if (n == -EACCES || n == -EPERM || !n) break;
        if (n < 0 || (size_t)n > sizeof buf) { v->error = n < 0 ? n : -EIO; break; }
        for (size_t pos = 0; pos < (size_t)n && !v->error;) {
            const struct dirent *d = (const void *)(buf + pos);
            if (n - pos <= header || d->d_reclen <= header || d->d_reclen > n - pos ||
                d->d_reclen % 8 || !memchr(d->d_name, 0, d->d_reclen - header)) {
                v->error = -EIO;
                break;
            }
            if (strcmp(d->d_name, ".") && strcmp(d->d_name, "..") &&
                !listed_node(v, builtin, d->d_name)) add_entry(v, d->d_name, d->d_type);
            pos += d->d_reclen;
        }
    }
    __pachaos_native_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
    return v->error;
}

/* selinuxfs の照会は書き込みも使う。実際のマウントを確認し、
 * 同名の通常ディレクトリを sysfs の書き込み例外にしない。 */
static int selinux_path(const char *path)
{
    static const char root[] = "/sys/fs/selinux";
    size_t length = sizeof root - 1;
    return !strncmp(path, root, length) && (!path[length] || path[length] == '/');
}

int selinux_mount(const char *path)
{
    struct statfs info;
    return selinux_path(path) && !path_statfs(path, &info) && info.f_type == 0xf97cff8c;
}

/* 仮想ディレクトリの FD は native に渡せないため、解決した絶対パスを使う。 */
static long published_path(registers request, char *path, int flags, int trailing)
{
    int n = request.rax;
    int sys = !strncmp(path, "/sys/", 5);
    if (n == SYS_statfs && selinux_path(path)) {
        return path_statfs(path, (void *)request.rsi);
    }
    if (n == SYS_open || n == SYS_openat) {
        if (flags & O_CREAT || (flags & O_TMPFILE) == O_TMPFILE) return -EROFS;
        /* musl の O_ACCMODE は O_PATH も含む。書き込みフラグだけを検査する。 */
        if (sys && (flags & (O_WRONLY | O_RDWR | O_TRUNC)) && !selinux_mount(path)) {
            return -EROFS;
        }
    }
    if (sys && (n == SYS_access || n == SYS_faccessat || n == SYS_faccessat2) &&
        ((n == SYS_access ? request.rsi : request.rdx) & W_OK) && !selinux_mount(path)) {
        return -EACCES;
    }
    if (trailing) {
        size_t len = strlen(path);
        if (len >= 4095) return -ENAMETOOLONG;
        strcpy(path + len, "/");
    }
    if (n == SYS_statfs) {
        struct stat st;
        long rc = __pachaos_native_syscall(SYS_stat, (long)path, (long)&st, 0, 0, 0, 0);
        return rc ? rc : filesystem(path, (void *)request.rsi);
    }
    if (n == SYS_open || n == SYS_stat || n == SYS_lstat || n == SYS_readlink || n == SYS_access)
        request.rdi = (uintptr_t)path;
    else {
        request.rdi = AT_FDCWD;
        request.rsi = (uintptr_t)path;
    }
    return backing_call(&request);
}

static long query(struct virtual_file *v, registers *r, int flags, int trailing)
{
    int n = r->rax;
    int opening = n == SYS_open || n == SYS_openat;
    int link = n == SYS_readlink || n == SYS_readlinkat;
    int follow = !(link || n == SYS_lstat || (opening ? flags & O_NOFOLLOW : flags & AT_SYMLINK_NOFOLLOW));
    int rc = lookup_node(v, follow);
    if (rc == -ENOENT && published_tree(v->path))
        return published_path(*r, v->path, flags, trailing);
    if (!rc && opening && S_ISDIR(v->st.st_mode) && published_tree(v->path))
        rc = merge_directory(v);
    if (rc || v->error) return rc ? rc : v->error;
    if (trailing && !S_ISDIR(v->st.st_mode)) return -ENOTDIR;
    if (v->device != CGROUP) v->st.st_ino = inode(1, v->path);
    v->st.st_blksize = 4096;
    v->st.st_nlink = S_ISDIR(v->st.st_mode) ? 2 : 1;
    if (S_ISLNK(v->st.st_mode)) v->st.st_size = v->size;
    if (v->device == DEV_TTY && (!opening || (flags & O_PATH))) {
        struct terminal_ref path = {.number = terminal_number(v->path)};
        if (path.number >= 0) {
            int error = terminal_stat(&path, &v->st);
            if (error) {
                return error;
            }
        }
    }
    if (n == SYS_statfs) return filesystem(v->path, (void *)r->rsi);
    if (link) {
        if (!S_ISLNK(v->st.st_mode)) return -EINVAL;
        char *buf = (void *)(n == SYS_readlink ? r->rsi : r->rdx);
        size_t size = n == SYS_readlink ? r->rdx : r->r10;
        if (!size) return -EINVAL;
        if (!buf) return -EFAULT;
        if (size > v->size) size = v->size;
        memcpy(buf, v->data, size);
        return size;
    }
    if (v->alias < 0 && follow && S_ISLNK(v->st.st_mode)) {
        /* exe と cwd は FileD の名前空間に着地する。 */
        if (!v->data || mounted(v->data)) return -ELOOP;
        registers next = *r;
        if (n == SYS_open || n == SYS_stat || n == SYS_access) next.rdi = (uintptr_t)v->data;
        else { next.rdi = AT_FDCWD; next.rsi = (uintptr_t)v->data; }
        return file_call_linux(&next);
    }
    if (opening) return open_node(v, flags);
    if (n == SYS_access || n == SYS_faccessat || n == SYS_faccessat2) {
        unsigned mask = n == SYS_access ? r->rsi : r->rdx;
        if (mask & ~7u) return -EINVAL;
        if (v->device == DEV_INPUT && mask) {
            struct file_ids ids = current_credentials()->user;
            if ((mask & X_OK) || (flags & AT_EACCESS ? ids.effective : ids.real)) return -EACCES;
        }
        if (v->device == DEV_TTY) {
            int number = terminal_number(v->path);
            if (number >= 0) {
                bool real = !(flags & AT_EACCESS);
                return terminal_metadata(number, LPRS_TTY_ACCESS, mask, real);
            }
        }
        if ((v->device == CGROUP || v->oom_pid) && (mask & W_OK)) {
            struct file_ids uid = current_credentials()->user;
            unsigned id = flags & AT_EACCESS ? uid.effective : uid.real;
            if (id && (!v->oom_pid || id != v->st.st_uid)) return -EACCES;
        }
        if ((mask & W_OK) && !(v->st.st_mode & 0222)) return -EACCES;
        if ((mask & X_OK) && !(v->st.st_mode & 0111)) return -EACCES;
        return 0;
    }
    struct stat *out = (void *)(n == SYS_newfstatat ? r->rdx : r->rsi);
    if (!out) return -EFAULT;
    if (v->alias >= 0) {
        registers stat = {.rax = SYS_fstat, .rdi = v->alias, .rsi = (uintptr_t)out};
        return file_call_linux(&stat);
    }
    *out = v->st;
    return 0;
}

int virtual_path(registers *r, long *result)
{
    int n = r->rax, dir = AT_FDCWD, flags = 0;
    const char *path = (void *)r->rdi;
    switch (n) {
    case SYS_getcwd: {
        size_t bytes = strlen(cwd) + 1;
        if (r->rsi < bytes) *result = -ERANGE;
        else if (!path) *result = -EFAULT;
        else { memcpy((void *)path, cwd, bytes); *result = bytes; }
        return 1;
    }
    case SYS_chdir:
        *result = change_directory(path);
        return 1;
    case SYS_fchdir: case SYS_fstatfs: {
        int fd = r->rdi;
        struct description *s = description_for(fd);
        if (native_file(fd) < 0 && !s) *result = -EBADF;
        else if (n == SYS_fchdir) {
            if ((s && !s->file) || (!s && native_file(fd) < 3)) *result = -ENOTDIR;
            else *result = change_directory(file_name(fd));
        } else if ((s && s->kind == TERMINAL) || (!s && native_file(fd) < 3 && launch_info()->terminal)) {
            *result = filesystem(terminal_name(s), (void *)r->rsi);
        } else if (s && s->file) *result = filesystem(s->file->path, (void *)r->rsi);
        else if (!s && native_file(fd) >= 3) return 0;
        else *result = -ENOSYS;
        return 1;
    }
    case SYS_statfs: break;
    case SYS_open: flags = r->rsi; break;
    case SYS_stat: case SYS_lstat: case SYS_access: case SYS_readlink:
    case SYS_mkdir: case SYS_rmdir: case SYS_unlink: case SYS_mknod: break;
    case SYS_openat: case SYS_newfstatat: case SYS_readlinkat:
    case SYS_faccessat: case SYS_faccessat2: case SYS_mkdirat: case SYS_unlinkat: case SYS_mknodat:
        dir = r->rdi;
        path = (void *)r->rsi;
        if (n == SYS_openat) flags = r->rdx;
        if (n == SYS_newfstatat || n == SYS_faccessat2) flags = r->r10;
        if (n == SYS_newfstatat && path && !*path && (flags & AT_EMPTY_PATH) && dir != AT_FDCWD) {
            if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT)) {
                *result = -EINVAL;
                return 1;
            }
            registers stat = {.rax = SYS_fstat, .rdi = dir, .rsi = r->rdx};
            *result = file_call_linux(&stat);
            return 1;
        }
        break;
    default: return 0;
    }
    char full[4096] = {0};
    int rc = resolve_path(dir, path, full);
    if (!rc) {
        if (n == SYS_statfs) { *result = path_statfs(full, (void *)r->rsi); return 1; }
        if (full[0] && *path != '/' && (cwd[1] || dir != AT_FDCWD)) {
            registers absolute = *r;
            if (n == SYS_openat || n == SYS_newfstatat || n == SYS_readlinkat ||
                n == SYS_faccessat || n == SYS_faccessat2 || n == SYS_mkdirat ||
                n == SYS_unlinkat || n == SYS_mknodat) absolute.rsi = (uintptr_t)full;
            else absolute.rdi = (uintptr_t)full;
            *result = file_call_linux(&absolute);
            return 1;
        }
        return 0;
    }
    if (rc < 0) { *result = rc; return 1; }
    uint64_t anchor = 0;
    if (cgroup_path(full)) {
        if (*path != '/' && dir != AT_FDCWD) {
            struct description *base = description_for(dir);
            if (base && base->file && base->file->device == CGROUP)
                anchor = base->file->cgroup_id;
        }
        if (n == SYS_mkdir || n == SYS_mkdirat || n == SYS_rmdir ||
            (n == SYS_unlinkat && r->rdx == AT_REMOVEDIR)) {
            int create = n == SYS_mkdir || n == SYS_mkdirat;
            *result = cgroup_change(full, anchor, create ? LPRS_CGROUP_MKDIR : LPRS_CGROUP_RMDIR);
            return 1;
        }
    }
    switch (n) {
    case SYS_mknod: case SYS_mknodat: case SYS_mkdir: case SYS_mkdirat:
    case SYS_unlink: case SYS_unlinkat: case SYS_rmdir:
        *result = -EROFS;
        return 1;
    }
    struct virtual_file *v = calloc(1, sizeof *v);
    if (!v) { *result = -ENOMEM; return 1; }
    strcpy(v->path, full);
    v->alias = -1;
    v->cgroup_id = anchor;
    *result = query(v, r, flags, path[strlen(path)-1] == '/');
    if (*result < 0 || (n != SYS_open && n != SYS_openat) ||
        !description_for(*result) || description_for(*result)->file != v)
        virtual_close(v);
    return 1;
}

/* 共有オフセットの確定と同時に読む範囲を決める。getdents64 では
 * バッファ末尾に入りきらないレコードを次回のために残す。 */
static long snapshot(struct description *s, void *buf, size_t size, long offset, int directory)
{
    struct virtual_file *v = s->file;
    long *cursor = &s->state->position;
    for (;;) {
        long start = offset < 0 ? __atomic_load_n(cursor, __ATOMIC_RELAXED) : offset;
        if ((size_t)start >= v->size) return 0;
        size_t bytes = v->size - start;
        if (bytes > size) bytes = size;
        if (directory) {
            size_t used = 0;
            while (used < bytes) {
                struct dirent *d = (void *)(v->data + start + used);
                if (d->d_reclen > bytes - used) break;
                used += d->d_reclen;
            }
            if (!used) return -EINVAL;
            bytes = used;
        }
        if (offset < 0 && !__atomic_compare_exchange_n(cursor, &start, start + bytes, 0,
                                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
        memcpy(buf, v->data + start, bytes);
        return bytes;
    }
}

static long write_oom_score(int pid, const void *buf, size_t bytes)
{
    char input[64];
    if (bytes >= sizeof input || memchr(buf, 0, bytes)) return -EINVAL;
    memcpy(input, buf, bytes);
    input[bytes] = 0;
    char *end;
    long score = strtol(input, &end, 10);
    if (end == input || score < -1000 || score > 1000) return -EINVAL;
    while (*end && strchr(" \t\n\r\v\f", *end)) ++end;
    if (*end) return -EINVAL;
    int rc = job_call(LPRS_OOM_SET, pid, score);
    return rc ? rc : (long)bytes;
}

static long transfer(struct description *s, void *buf, size_t bytes, long offset, int writing)
{
    struct virtual_file *v = s->file;
    if (S_ISDIR(v->st.st_mode)) return -EISDIR;
    if (bytes && !buf) return -EFAULT;
    if (writing && v->map_pid) {
        if ((offset < 0 ? s->state->position : offset) != 0) return -EINVAL;
        long written = write_user_map(v, buf, bytes);
        if (written > 0 && offset < 0) s->state->position += written;
        return written;
    }
    if (writing && v->attr) {
        /* libselinux は次回 exec の指定を解除するときに長さ 0 で書く。 */
        if (v->attr_pid != process_id() || v->attr_tid != thread_id()) {
            return -EACCES;
        }
        if ((offset < 0 ? s->state->position : offset) != 0) {
            return -EINVAL;
        }
        long written = write_attribute(v->attr, bytes ? buf : "", bytes);
        if (written > 0 && offset < 0) {
            s->state->position += written;
        }
        return written;
    }
    if (!bytes) return 0;
    if (v->device == CGROUP || v->oom_pid) {
        if (writing) {
            long n = v->oom_pid ? write_oom_score(v->oom_pid, buf, bytes)
                                : cgroup_write_file(v, buf, bytes);
            if (n > 0 && offset < 0) __atomic_fetch_add(&s->state->position, n, __ATOMIC_RELAXED);
            return n;
        }
        if (!(offset < 0 ? __atomic_load_n(&s->state->position, __ATOMIC_RELAXED) : offset) ||
            !v->data) {
            if (v->oom_pid) {
                struct lprs_response reply;
                int rc = job_query(LPRS_OOM_GET, v->oom_pid, 0, &reply);
                if (rc) return rc;
                v->size = 0;
                append_text(v, "%d\n", reply.status);
                if (v->error) return v->error;
            } else {
                int rc = cgroup_refresh(v);
                if (rc) return rc;
            }
        }
    }
    /* PID 1 は起動時に開いた mountinfo を、変更通知のたびに先頭から読む。 */
    if (v->mounts && !(offset < 0 ? __atomic_load_n(&s->state->position, __ATOMIC_RELAXED) : offset)) {
        v->size = 0;
        append_mounts(v);
        if (v->error) return v->error;
    }
    if (v->hostname && !(offset < 0 ? __atomic_load_n(&s->state->position, __ATOMIC_RELAXED) : offset)) {
        char name[65];
        session_hostname(name);
        v->size = 0;
        append_text(v, "%s\n", name);
        if (v->error) return v->error;
    }
    if (writing) return v->device == DEV_FULL ? -ENOSPC : (long)bytes;
    switch (v->device) {
    case DEV_NULL: return 0;
    case DEV_ZERO: case DEV_FULL: memset(buf, 0, bytes); return bytes;
    case DEV_RANDOM: return __pachaos_native_syscall(SYS_getrandom, (long)buf, bytes, 0, 0, 0, 0);
    default: return snapshot(s, buf, bytes, offset, 0);
    }
}

long virtual_io(struct description *s, registers *r)
{
    struct virtual_file *v = s->file;
    int n = r->rax, flags = s->state->flags;
    long b = r->rsi, c = r->rdx;
    if (n == SYS_fstat) {
        if (!b) return -EFAULT;
        struct stat st = v->st;
        if (v->device == DEV_TTY) {
            struct terminal_ref tty = {.number = terminal_number(v->path)};
            if (lprs_is_vt(tty.number)) return terminal_stat(&tty, (void *)b);
        }
        if (v->device == CGROUP) {
            int rc = cgroup_stat(v);
            if (rc == -ENODEV) st.st_nlink = 0;
            else if (rc) return rc;
        }
        *(struct stat *)b = st;
        return 0;
    }
    if (n == SYS_fcntl && b == F_GETFL) return flags;
    if (flags & O_PATH) return -EBADF;
    if (n == SYS_fcntl && b == F_SETFL) {
        s->state->flags = (flags & ~O_NONBLOCK) | (c & O_NONBLOCK);
        return 0;
    }
    int writing = n == SYS_write || n == SYS_writev || n == SYS_pwrite64;
    int reading = n == SYS_read || n == SYS_readv || n == SYS_pread64;
    if ((writing && (flags & O_ACCMODE) == O_RDONLY) ||
        (reading && (flags & O_ACCMODE) == O_WRONLY)) return -EBADF;
    if (n == SYS_lseek) {
        if (v->device != TEXT && v->device != CGROUP) return 0;
        long *pos = &s->state->position;
        long base = c == SEEK_SET ? 0 : c == SEEK_CUR ? __atomic_load_n(pos, __ATOMIC_RELAXED) :
                    c == SEEK_END ? (long)v->size : -1;
        if (base < 0 || b < -base || b > INT64_MAX - base) return -EINVAL;
        long next = base + b;
        if (S_ISDIR(v->st.st_mode)) {
            size_t at = 0;
            while (at < v->size && at < (size_t)next)
                at += ((struct dirent *)(v->data + at))->d_reclen;
            if (at != (size_t)next) return -EINVAL;
        }
        __atomic_store_n(pos, next, __ATOMIC_RELAXED);
        return next;
    }
    if (n == SYS_getdents64) {
        if (!S_ISDIR(v->st.st_mode)) return -ENOTDIR;
        if (!b) return -EFAULT;
        if (v->device == CGROUP &&
            (!__atomic_load_n(&s->state->position, __ATOMIC_RELAXED) || !v->data)) {
            int rc = cgroup_refresh(v);
            if (rc) return rc;
        }
        return snapshot(s, (void *)b, c, -1, 1);
    }
    if (!writing && !reading) return n == SYS_ioctl ? -ENOTTY : -EINVAL;
    if (n == SYS_readv || n == SYS_writev) {
        if ((unsigned long)c > 1024) return -EINVAL;
        if (c && !b) return -EFAULT;
        struct iovec *iov = (void *)b;
        if (writing && (v->device == CGROUP || v->oom_pid)) {
            /* writev の全要素で一つの値。途中までの PID やスコアを適用しない。 */
            char input[4096];
            size_t used = 0;
            for (int i = 0; i < c; ++i) {
                size_t size = iov[i].iov_len;
                if (!size) continue;
                if (size >= sizeof input - used) return -E2BIG;
                if (!iov[i].iov_base) return -EFAULT;
                memcpy(input + used, iov[i].iov_base, size);
                used += size;
            }
            return transfer(s, input, used, -1, 1);
        }
        long total = 0;
        for (int i = 0; i < c; ++i) {
            long count = transfer(s, iov[i].iov_base, iov[i].iov_len, -1, writing);
            if (count < 0) return total ? total : count;
            total += count;
            if ((size_t)count < iov[i].iov_len) break;
        }
        return total;
    }
    int positioned = n == SYS_pread64 || n == SYS_pwrite64;
    if (positioned && (long)r->r10 < 0) return -EINVAL;
    return transfer(s, (void *)b, c, positioned ? (long)r->r10 : -1, writing);
}
