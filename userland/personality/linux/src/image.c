#define _GNU_SOURCE
#include <filed/scan.h>
#include <filed/wire.h>
#include <pachaos/files.h>
#include "../../../lpr_supervisor/include/lpr_supervisor/capabilities.h"
#include "../../../lpr_supervisor/include/lpr_supervisor/script.h"
#include "virtual.h"
#include <elf.h>
#include <stdbool.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PAGE = 4096, STACK = 1024 * 1024, MAX_ARGS = 1024 };
struct object {
    void *base;
    size_t size;
    uintptr_t bias, entry, phdr;
    unsigned count;
    char interp[256];
};

struct program {
    struct object app, loader;
    void *stack;
};
static struct program current;

static void release(struct program *p)
{
    struct object *objects[] = {&p->app, &p->loader};
    for (unsigned i = 0; i < 2; ++i) {
        struct object *o = objects[i];
        if (!o->base) {
            continue;
        }
        munmap(o->base, o->size);
    }
    if (p->stack) {
        munmap(p->stack, STACK);
    }
}

static int map_object(struct object *o, const unsigned char *data, size_t size, bool preview,
                      int file_fd, int rx_fd, unsigned rx_offset, unsigned rx_length)
{
    const Elf64_Ehdr *h = (const void *)data;
    if (size < sizeof *h || memcmp(h->e_ident, ELFMAG, SELFMAG) ||
        h->e_ident[EI_CLASS] != ELFCLASS64 || h->e_ident[EI_DATA] != ELFDATA2LSB ||
        h->e_machine != EM_X86_64 || (h->e_type != ET_DYN && h->e_type != ET_EXEC) ||
        h->e_phentsize != sizeof(Elf64_Phdr) || h->e_phoff > size || h->e_phoff % 8 ||
        h->e_phnum > (size - h->e_phoff) / sizeof(Elf64_Phdr)) {
        return -ENOEXEC;
    }

    const Elf64_Phdr *ph = (const void *)(data + h->e_phoff);
    uint64_t lo = UINT64_MAX, hi = 0;
    for (unsigned i = 0; i < h->e_phnum; i++) {
        const Elf64_Phdr *s = ph + i;
        if (s->p_offset > size || s->p_filesz > size - s->p_offset) {
            return -ENOEXEC;
        }
        if (s->p_type == PT_INTERP) {
            if (o->interp[0] || s->p_filesz < 2 || s->p_filesz > sizeof o->interp ||
                data[s->p_offset + s->p_filesz - 1] || data[s->p_offset] != '/') {
                return -ENOEXEC;
            }
            memcpy(o->interp, data + s->p_offset, s->p_filesz);
        }
        if (s->p_type != PT_LOAD) {
            continue;
        }
        if (s->p_filesz > s->p_memsz || s->p_vaddr >= (1ull << 47) ||
            s->p_memsz > (1ull << 47) - s->p_vaddr || (s->p_vaddr - s->p_offset) % PAGE ||
            (s->p_flags & PF_X && s->p_flags & PF_W)) {
            return -ENOEXEC;
        }
        if (s->p_vaddr < lo) {
            lo = s->p_vaddr & -PAGE;
        }
        if (s->p_vaddr + s->p_memsz > hi) {
            hi = s->p_vaddr + s->p_memsz;
        }
    }
    if (hi <= lo || hi - lo > PTRDIFF_MAX) {
        return -ENOEXEC;
    }
    o->size = (hi - lo + PAGE - 1) & -PAGE;
    /* 新しい Task で配置する場合は旧イメージと衝突しない仮の番地で検査する。 */
    int fixed = !preview && h->e_type == ET_EXEC;
    void *base = mmap((void *)(fixed ? lo : 0x400000000ull), o->size, PROT_NONE,
                      MAP_ANONYMOUS | MAP_PRIVATE | (fixed ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (base == MAP_FAILED) {
        return -errno;
    }
    o->base = base;
    o->bias = (uintptr_t)base - lo;
    o->count = h->e_phnum;

    /* 命令の検査と書換えが済むまで実行権を付けない。 */
    for (unsigned i = 0; i < h->e_phnum; ++i) {
        const Elf64_Phdr *s = ph + i;
        if (s->p_type != PT_LOAD || !s->p_memsz) {
            continue;
        }
        unsigned char *dest = (void *)(o->bias + s->p_vaddr);
        size_t prefix = s->p_vaddr % PAGE;
        size_t length = prefix + s->p_memsz;
        if (h->e_phoff >= s->p_offset &&
            h->e_phoff + o->count * sizeof *ph <= s->p_offset + s->p_filesz) {
            o->phdr = (uintptr_t)dest + h->e_phoff - s->p_offset;
        }
        if ((s->p_flags & PF_X) && rx_fd >= 0 && !prefix && s->p_offset == rx_offset &&
            s->p_memsz <= rx_length) {
            if (h->e_entry >= s->p_vaddr && h->e_entry - s->p_vaddr < s->p_filesz) {
                o->entry = o->bias + h->e_entry;
            }
            if (map_code(rx_fd, (uintptr_t)dest, rx_length, MAP_FIXED) < 0) {
                return -ENOMEM;
            }
            continue;
        }
        if (!(s->p_flags & (PF_W | PF_X)) && file_fd >= 0 && !prefix && !(s->p_offset % PAGE) &&
            s->p_filesz == s->p_memsz) {
            size_t mapped = (s->p_memsz + PAGE - 1) & -PAGE;
            struct pacha_mapping m = {
                .address = (uintptr_t)dest,
                .bytes = mapped,
                .offset = s->p_offset,
                .source = file_fd,
                .protection = PACHA_VM_READ,
                .ceiling = PACHA_VM_READ,
                .private_copy = 1,
                .placement = PACHA_REPLACE,
            };
            struct pacha_value addr;
            if (!pacha_sys_memory_map(PACHA_LIBC_SELF,
                                      (struct pacha_list){(uintptr_t)&m, 1}, &addr, 1)) {
                continue;
            }
        }
        if (mprotect(dest - prefix, length, PROT_READ | PROT_WRITE)) {
            return -errno;
        }
        memcpy(dest, data + s->p_offset, s->p_filesz);
        int prot = PROT_READ | ((s->p_flags & PF_W) ? PROT_WRITE : 0);
        if (s->p_flags & PF_X) {
            int error = scan_segment(dest, s->p_filesz, NULL);
            if (error) {
                return error;
            }
            if (h->e_entry >= s->p_vaddr && h->e_entry - s->p_vaddr < s->p_filesz) {
                o->entry = o->bias + h->e_entry;
            }
            if (!safe_code((uintptr_t)dest - prefix, (length + PAGE - 1) & -PAGE))
                return -EACCES;
            prot |= PROT_EXEC;
        }
        if (mprotect(dest - prefix, length, prot)) {
            return -errno;
        }
    }
    guest_pages((uintptr_t)base, o->size);
    return o->entry && o->phdr ? 0 : -ENOEXEC;
}

static int map_inherited(struct object *object, size_t size, int file_fd, int code_fd,
                         struct lprs_code code)
{
    const void *view = file_readonly_window(file_fd, (size + PAGE - 1) & -PAGE);
    int error = -ENOMEM;
    if (view) {
        error = map_object(object, view, size, false, file_fd, code.length ? code_fd : -1,
                           code.offset, code.length);
        exec_unmap(view, size);
    }
    /* 確定した各セグメントが自身の参照を持つ。ゲスト開始前に初期 FD を返す。 */
    pacha_sys_fd_close(file_fd);
    if (code.length)
        pacha_sys_fd_close(code_fd);
    return error;
}

static int load_interpreter(struct object *object, const char *path)
{
    struct lprs_load_result image;
    const void *view;
    int file_fd = -1, rx_fd = -1;
    int error = exec_image(path, AT_FDCWD, 0, IMAGE_LOADER, &image, &view, &file_fd, &rx_fd,
                           NULL, NULL);
    if (error) {
        return error;
    }

    error = map_object(object, view, image.size, false, file_fd, rx_fd,
                       image.rx_offset, image.rx_length);
    exec_unmap(view, image.size);
    if (file_fd >= 0) pacha_sys_fd_close(file_fd);
    if (rx_fd >= 0) pacha_sys_fd_close(rx_fd);
    return error;
}

static int stack(struct program *p, registers *r, const char *path, char *const argv[],
                 char *const env[])
{
    void *base = mmap(NULL, STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        return -errno;
    }
    p->stack = base;
    guest_pages((uintptr_t)base, STACK);
    char *top = (char *)base + STACK - 16;
    if (getrandom(top, 16, 0) != 16) {
        return -EIO;
    }
    const struct file_credentials *ids = current_credentials();
    bool secure = launch_info()->gained_caps && !current.app.base;
    secure |= ids->user.real != ids->user.effective;
    secure |= ids->group.real != ids->group.effective;

    uintptr_t aux[] = {AT_SECURE, secure,
                       AT_PHDR,   p->app.phdr,
                       AT_PHENT,  sizeof(Elf64_Phdr),
                       AT_PHNUM,  p->app.count,
                       AT_PAGESZ, PAGE,
                       AT_ENTRY,  p->app.entry,
                       AT_BASE,   p->loader.bias,
                       AT_RANDOM, (uintptr_t)top,
                       AT_CLKTCK, 100,
                       AT_UID,    ids->user.real,
                       AT_EUID,   ids->user.effective,
                       AT_GID,    ids->group.real,
                       AT_EGID,   ids->group.effective,
                       AT_EXECFN, 0,
                       AT_NULL,   0};
    size_t n = strnlen(path, PAGE) + 1;
    if (n > PAGE) {
        return -E2BIG;
    }
    top -= n;
    aux[sizeof aux / sizeof *aux - 3] = (uintptr_t)memcpy(top, path, n);
    uintptr_t words[MAX_ARGS + 3];
    unsigned used = 1;
    for (unsigned group = 0; group < 2; group++) {
        char *const *list = group ? env : argv;
        for (; list && *list; list++) {
            if (used > MAX_ARGS) {
                return -E2BIG;
            }
            size_t bytes = strnlen(*list, STACK / 2) + 1;
            if (bytes > (size_t)(top - (char *)base) - STACK / 2) {
                return -E2BIG;
            }
            top -= bytes;
            words[used++] = (uintptr_t)memcpy(top, *list, bytes);
        }
        if (!group) {
            words[0] = used - 1;
        }
        words[used++] = 0;
    }
    size_t bytes = used * sizeof *words;
    uintptr_t sp = ((uintptr_t)top - bytes - sizeof aux) & -16ull;
    memcpy((void *)sp, words, bytes);
    memcpy((void *)(sp + bytes), aux, sizeof aux);
    *r = (registers){
        .rip = p->loader.entry ? p->loader.entry : p->app.entry, .rsp = sp, .rflags = 0x202};
    return 0;
}

/* #! の残りは空白を含んでも一個の引数。次の実行に入る前に
 * スクリプト本体の一時写像を返す。 */
static int script(registers *r, const char *path, char *const argv[], char *const env[],
                  const void *view, size_t size, unsigned depth)
{
    struct script_line line;
    int error = parse_script(&line, view, size);
    exec_unmap(view, size);
    if (error) {
        return error;
    }
    char *program = line.program;
    char *option = line.option;

    char **args = calloc(MAX_ARGS + 1, sizeof *args);
    if (!args) {
        return -ENOMEM;
    }
    size_t count = 0;
    args[count++] = program;
    if (*option) {
        args[count++] = option;
    }
    args[count++] = (char *)path;
    for (size_t i = 1; argv && argv[0] && argv[i]; ++i) {
        if (count == MAX_ARGS) {
            free(args);
            return -E2BIG;
        }
        args[count++] = argv[i];
    }

    int result = load_at(r, AT_FDCWD, program, args, env, 0, depth + 1);
    free(args);
    return result;
}

int load_program(registers *r, const char *path, char *const argv[], char *const env[])
{
    return load_at(r, AT_FDCWD, path, argv, env, 0, 0);
}

int load_at(registers *r, int dir, const char *path, char *const argv[], char *const env[],
            unsigned flags, unsigned depth)
{
    if (depth > 4) {
        return -ELOOP;
    }
    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) {
        return -EINVAL;
    }
    /* argvとenvが旧スタックを指す間は旧イメージを維持する。 */
    char absolute[4096];
    if (!path) {
        return -EFAULT;
    }
    if (!*path && !(flags & AT_EMPTY_PATH)) {
        return -ENOENT;
    }
    if (!strcmp(path, "/proc/self/exe")) {
        registers link = {.rax = SYS_readlink,
                          .rdi = (uintptr_t)path,
                          .rsi = (uintptr_t)absolute,
                          .rdx = sizeof absolute};
        long count = file_call_linux(&link);
        if (count < 0) {
            return count;
        }
        if ((size_t)count >= sizeof absolute) {
            return -ENAMETOOLONG;
        }
        absolute[count] = 0;
        path = absolute;
    } else if (dir == AT_FDCWD && *path && *path != '/') {
        const char *dir = working_directory();
        int len = snprintf(absolute, sizeof absolute, "%s/%s", dir[1] ? dir : "", path);
        if (len < 0 || (size_t)len >= sizeof absolute) {
            return -ENAMETOOLONG;
        }
        path = absolute;
    }
    struct program next = {0};
    const struct lprs_start *init = launch_info();
    int rc;
    int replace = 0;
    if (init->exec_pid && !current.app.base) {
        rc = map_inherited(&next.app, init->program_size, LPRS_APP_FILE, LPRS_APP_CODE,
                           init->app_code);
        if (!rc && next.app.interp[0])
            rc = map_inherited(&next.loader, init->loader_size, LPRS_LOADER_FILE,
                               LPRS_LOADER_CODE, init->loader_code);
    } else if (init->program_size && !current.app.base) {
        const unsigned char *bytes = (const void *)LPRS_PACKED;
        rc = map_object(&next.app, bytes, init->program_size, false, -1, -1, 0, 0);

        if (!rc && next.app.interp[0]) {
            size_t offset = (init->program_size + 7) & ~(size_t)7;
            rc = map_object(&next.loader, bytes + offset, init->loader_size, false, -1, -1, 0, 0);
        }
    } else if (init->program_size && !init->exec_pid) {
        return -ENOENT;
    } else {
        struct lprs_load_result image;
        const void *view;
        int file_fd = -1, rx_fd = -1, ld_file_fd = -1, ld_rx_fd = -1;
        int role = depth ? IMAGE_SCRIPT_INTERPRETER : IMAGE_PROGRAM;
        /* /proc/self/fd は FileD の名前空間にはない。execveat と同じく、
         * 保存したファイル名を引き直さず、開いたままのハンドルを渡す。 */
        if (!strncmp(path, "/proc/self/fd/", 14) || !strncmp(path, "/dev/fd/", 8)) {
            int fd = decimal(path + (path[1] == 'p' ? 14 : 8));
            if (fd >= 0) {
                if (flags & AT_SYMLINK_NOFOLLOW) return -ELOOP;
                if (native_file(fd) < 3) return description_for(fd) ? -EACCES : -ENOENT;
                path = "";
                dir = fd;
                flags |= AT_EMPTY_PATH;
            }
        }
        rc = exec_image(path, dir, flags, role, &image, &view, &file_fd, &rx_fd,
                        &ld_file_fd, &ld_rx_fd);
        if (rc) {
            return rc;
        }

        bool is_script = image.size >= 2 && !memcmp(view, "#!", 2);
        if (*path != '/' && dir != AT_FDCWD) {
            /* インタプリタが開き直すときに基準 FD が消えてしまう。 */
            if (is_script && file_cloexec(dir)) {
                exec_unmap(view, image.size);
                if (file_fd >= 0) pacha_sys_fd_close(file_fd);
                if (rx_fd >= 0) pacha_sys_fd_close(rx_fd);
                if (ld_file_fd >= 0) pacha_sys_fd_close(ld_file_fd);
                if (ld_rx_fd >= 0) pacha_sys_fd_close(ld_rx_fd);
                return -ENOENT;
            }
            int n = snprintf(absolute, sizeof absolute, "/dev/fd/%d%s%s", dir, *path ? "/" : "",
                             path);
            if (n < 0 || (size_t)n >= sizeof absolute) {
                exec_unmap(view, image.size);
                if (file_fd >= 0) pacha_sys_fd_close(file_fd);
                if (rx_fd >= 0) pacha_sys_fd_close(rx_fd);
                if (ld_file_fd >= 0) pacha_sys_fd_close(ld_file_fd);
                if (ld_rx_fd >= 0) pacha_sys_fd_close(ld_rx_fd);
                return -ENAMETOOLONG;
            }
            path = absolute;
        }
        if (is_script) {
            if (file_fd >= 0) pacha_sys_fd_close(file_fd);
            if (rx_fd >= 0) pacha_sys_fd_close(rx_fd);
            if (ld_file_fd >= 0) pacha_sys_fd_close(ld_file_fd);
            if (ld_rx_fd >= 0) pacha_sys_fd_close(ld_rx_fd);
            rc = script(r, path, argv, env, view, image.size, depth);
            if (rc) {
                job_call(LPRS_CANCEL_IMAGE, 0, 0);
            }
            return rc;
        }

        replace = image.replace;
        rc = map_object(&next.app, view, image.size, replace, file_fd, rx_fd,
                        image.rx_offset, image.rx_length);
        exec_unmap(view, image.size);
        if (file_fd >= 0) pacha_sys_fd_close(file_fd);
        if (rx_fd >= 0) pacha_sys_fd_close(rx_fd);
        if (!rc && next.app.interp[0]) {
            if (ld_file_fd >= 0 && ld_rx_fd >= 0 && image.loader_size) {
                rc = map_inherited(&next.loader, image.loader_size, ld_file_fd, ld_rx_fd,
                                   (struct lprs_code){image.loader_rx_offset,
                                                      image.loader_rx_length});
                ld_file_fd = -1;
                ld_rx_fd = -1;
            } else {
                rc = load_interpreter(&next.loader, next.app.interp);
            }
        }
        if (ld_file_fd >= 0) pacha_sys_fd_close(ld_file_fd);
        if (ld_rx_fd >= 0) pacha_sys_fd_close(ld_rx_fd);
    }

    if (!rc && next.loader.interp[0]) {
        rc = -ENOEXEC;
    }

    registers start;
    if (!rc) {
        rc = stack(&next, &start, path, argv, env);
    }

    if (!rc && replace) {
        rc = exec_replace(path, argv, env);
    }

    if (!rc && current.app.base) {
        rc = credentials_exec();
    }

    if (rc) {
        if (replace) {
            job_call(LPRS_CANCEL_IMAGE, 0, 0);
        }

        release(&next);
        return rc;
    }

    *r = start;
    publish_program(path, argv);
    files_exec();
    memory_exec();
    release(&current);
    current = next;
    thread_exec();
    signal_exec();
    return 0;
}

void append_image(struct virtual_file *v, const char *path)
{
    struct image_range image[] = {
        {(uintptr_t)current.app.base, current.app.size, path},
        {(uintptr_t)current.loader.base, current.loader.size, current.app.interp},
        {(uintptr_t)current.stack, STACK, "[stack]"},
    };
    append_areas(v, image, sizeof image / sizeof *image);
}
