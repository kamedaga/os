#define _GNU_SOURCE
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
        discard_sites((uintptr_t)o->base, (uintptr_t)o->base + o->size);
        munmap(o->base, o->size);
    }
    if (p->stack) {
        munmap(p->stack, STACK);
    }
}

static int map_object(struct object *o, const unsigned char *data, size_t size, bool preview)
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
        if (mprotect(dest - prefix, length, PROT_READ | PROT_WRITE)) {
            return -errno;
        }
        memcpy(dest, data + s->p_offset, s->p_filesz);
        if (h->e_phoff >= s->p_offset &&
            h->e_phoff + o->count * sizeof *ph <= s->p_offset + s->p_filesz) {
            o->phdr = (uintptr_t)dest + h->e_phoff - s->p_offset;
        }
        int prot = PROT_READ | ((s->p_flags & PF_W) ? PROT_WRITE : 0);
        if (s->p_flags & PF_X) {
            struct sites *sites;
            int error = patch_code(dest, s->p_filesz, -1, 0, &sites);
            if (error) {
                return error;
            }
            install_sites(sites, (uintptr_t)dest);
            if (h->e_entry >= s->p_vaddr && h->e_entry - s->p_vaddr < s->p_filesz) {
                o->entry = o->bias + h->e_entry;
            }
            prot |= PROT_EXEC;
        }
        if (mprotect(dest - prefix, length, prot)) {
            return -errno;
        }
    }
    return o->entry && o->phdr ? 0 : -ENOEXEC;
}

static int load_interpreter(struct object *object, const char *path)
{
    struct lprs_load_result image;
    const void *view;
    int error = exec_image(path, AT_FDCWD, 0, IMAGE_LOADER, &image, &view);
    if (error) {
        return error;
    }

    error = map_object(object, view, image.size, false);
    exec_unmap(view, image.size);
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
    if (init->program_size && !current.app.base) {
        const unsigned char *bytes = (const void *)LPRS_PACKED;
        rc = map_object(&next.app, bytes, init->program_size, false);

        if (!rc && next.app.interp[0]) {
            size_t alignment = init->exec_pid ? PAGE : 8;
            size_t offset = (init->program_size + alignment - 1) & ~(alignment - 1);
            rc = map_object(&next.loader, bytes + offset, init->loader_size, false);
        }
    } else if (init->program_size && !init->exec_pid) {
        return -ENOENT;
    } else {
        struct lprs_load_result image;
        const void *view;
        int role = depth ? IMAGE_SCRIPT_INTERPRETER : IMAGE_PROGRAM;
        rc = exec_image(path, dir, flags, role, &image, &view);
        if (rc) {
            return rc;
        }

        bool is_script = image.size >= 2 && !memcmp(view, "#!", 2);
        if (*path != '/' && dir != AT_FDCWD) {
            /* インタプリタが開き直すときに基準 FD が消えてしまう。 */
            if (is_script && file_cloexec(dir)) {
                exec_unmap(view, image.size);
                return -ENOENT;
            }
            int n = snprintf(absolute, sizeof absolute, "/dev/fd/%d%s%s", dir, *path ? "/" : "",
                             path);
            if (n < 0 || (size_t)n >= sizeof absolute) {
                exec_unmap(view, image.size);
                return -ENAMETOOLONG;
            }
            path = absolute;
        }
        if (is_script) {
            rc = script(r, path, argv, env, view, image.size, depth);
            if (rc) {
                job_call(LPRS_CANCEL_IMAGE, 0, 0);
            }
            return rc;
        }

        replace = image.replace;
        rc = map_object(&next.app, view, image.size, replace);
        exec_unmap(view, image.size);
        if (!rc && next.app.interp[0]) {
            rc = load_interpreter(&next.loader, next.app.interp);
        }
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
    uintptr_t base = (uintptr_t)current.app.base;
    append_regions(v, base, base + current.app.size, path);
    base = (uintptr_t)current.loader.base;
    append_regions(v, base, base + current.loader.size, current.app.interp);
    base = (uintptr_t)current.stack;
    append_regions(v, base, base + STACK, "[stack]");
}
