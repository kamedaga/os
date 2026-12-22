#define _GNU_SOURCE
#include "virtual.h"
#include <elf.h>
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
        if (!o->base) continue;
        discard_sites((uintptr_t)o->base, (uintptr_t)o->base + o->size);
        munmap(o->base, o->size);
    }
    if (p->stack) munmap(p->stack, STACK);
}

static int read_all(int fd, void *dst, size_t size)
{
    while (size) {
        ssize_t n = read(fd, dst, size);
        if (n <= 0) return n ? -errno : -ENOEXEC;
        dst = (char *)dst + n;
        size -= n;
    }
    return 0;
}

static int map_object(struct object *o, const unsigned char *data, size_t size)
{
    const Elf64_Ehdr *h = (const void *)data;
    if (size < sizeof *h || memcmp(h->e_ident, ELFMAG, SELFMAG) ||
        h->e_ident[EI_CLASS] != ELFCLASS64 || h->e_ident[EI_DATA] != ELFDATA2LSB ||
        h->e_machine != EM_X86_64 || (h->e_type != ET_DYN && h->e_type != ET_EXEC) ||
        h->e_phentsize != sizeof(Elf64_Phdr) || h->e_phoff > size || h->e_phoff % 8 ||
        h->e_phnum > (size - h->e_phoff) / sizeof(Elf64_Phdr)) return -ENOEXEC;

    const Elf64_Phdr *ph = (const void *)(data + h->e_phoff);
    uint64_t lo = UINT64_MAX, hi = 0;
    for (unsigned i = 0; i < h->e_phnum; i++) {
        const Elf64_Phdr *s = ph + i;
        if (s->p_offset > size || s->p_filesz > size - s->p_offset) return -ENOEXEC;
        if (s->p_type == PT_INTERP) {
            if (o->interp[0] || s->p_filesz < 2 || s->p_filesz > sizeof o->interp ||
                data[s->p_offset + s->p_filesz - 1] || data[s->p_offset] != '/') return -ENOEXEC;
            memcpy(o->interp, data + s->p_offset, s->p_filesz);
        }
        if (s->p_type != PT_LOAD) continue;
        if (s->p_filesz > s->p_memsz || s->p_vaddr >= (1ull << 47) ||
            s->p_memsz > (1ull << 47) - s->p_vaddr ||
            (s->p_vaddr - s->p_offset) % PAGE || (s->p_flags & PF_X && s->p_flags & PF_W))
            return -ENOEXEC;
        if (s->p_vaddr < lo) lo = s->p_vaddr & -PAGE;
        if (s->p_vaddr + s->p_memsz > hi) hi = s->p_vaddr + s->p_memsz;
    }
    if (hi <= lo || hi - lo > PTRDIFF_MAX) return -ENOEXEC;
    o->size = (hi - lo + PAGE - 1) & -PAGE;
    int fixed = h->e_type == ET_EXEC;
    void *base = mmap((void *)(fixed ? lo : 0x400000000ull), o->size, PROT_NONE,
                      MAP_ANONYMOUS | MAP_PRIVATE | (fixed ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (base == MAP_FAILED) return -errno;
    o->base = base;
    o->bias = (uintptr_t)base - lo;
    o->count = h->e_phnum;

    /* 命令の検査と書換えが済むまで実行権を付けない。 */
    for (unsigned i = 0; i < h->e_phnum; ++i) {
        const Elf64_Phdr *s = ph + i;
        if (s->p_type != PT_LOAD || !s->p_memsz) continue;
        unsigned char *dest = (void *)(o->bias + s->p_vaddr);
        size_t prefix = s->p_vaddr % PAGE;
        size_t length = prefix + s->p_memsz;
        if (mprotect(dest - prefix, length, PROT_READ | PROT_WRITE)) return -errno;
        memcpy(dest, data + s->p_offset, s->p_filesz);
        if (h->e_phoff >= s->p_offset && h->e_phoff + o->count * sizeof *ph <= s->p_offset + s->p_filesz)
            o->phdr = (uintptr_t)dest + h->e_phoff - s->p_offset;
        int prot = PROT_READ | ((s->p_flags & PF_W) ? PROT_WRITE : 0);
        if (s->p_flags & PF_X) {
            struct sites *sites;
            int error = patch_code(dest, s->p_filesz, &sites);
            if (error) return error;
            install_sites(sites, (uintptr_t)dest);
            if (h->e_entry >= s->p_vaddr && h->e_entry - s->p_vaddr < s->p_filesz)
                o->entry = o->bias + h->e_entry;
            prot |= PROT_EXEC;
        }
        if (mprotect(dest - prefix, length, prot)) return -errno;
    }
    return o->entry && o->phdr ? 0 : -ENOEXEC;
}

/* 読み取ったファイル自身の所有者とモードを調べる。パスを再検索すると
 * rename で別のファイルにすり替わり得る。 */
static int executable(const struct stat *st)
{
    if (!S_ISREG(st->st_mode)) return 0;
    if (!identity.user.fs) return st->st_mode & 0111;
    if (identity.user.fs == st->st_uid) return st->st_mode & S_IXUSR;
    if (identity.group.fs == st->st_gid) return st->st_mode & S_IXGRP;
    for (unsigned i = 0; i < identity.count; ++i)
        if (identity.groups[i] == st->st_gid) return st->st_mode & S_IXGRP;
    return st->st_mode & S_IXOTH;
}

static int load(struct object *o, const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    struct stat st;
    int rc = fstat(fd, &st) ? -errno : 0;
    if (!rc && !executable(&st)) rc = -EACCES;
    if (!rc && st.st_size <= 0) rc = -ENOEXEC;
    unsigned char *data = rc ? NULL : malloc(st.st_size);
    if (!rc && !data) rc = -ENOMEM;
    if (!rc) rc = read_all(fd, data, st.st_size);
    close(fd);
    if (!rc) rc = map_object(o, data, st.st_size);
    free(data);
    return rc;
}

static int stack(struct program *p, registers *r, const char *path,
                 char *const argv[], char *const env[])
{
    void *base = mmap(NULL, STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return -errno;
    p->stack = base;
    char *top = (char *)base + STACK - 16;
    if (getrandom(top, 16, 0) != 16) return -EIO;
    uintptr_t aux[] = {
        AT_PHDR, p->app.phdr, AT_PHENT, sizeof(Elf64_Phdr), AT_PHNUM, p->app.count,
        AT_PAGESZ, PAGE, AT_ENTRY, p->app.entry, AT_BASE, p->loader.bias,
        AT_RANDOM, (uintptr_t)top, AT_CLKTCK, 100, AT_UID, identity.user.real, AT_EUID, identity.user.effective,
        AT_GID, identity.group.real, AT_EGID, identity.group.effective, AT_EXECFN, 0, AT_NULL, 0
    };
    size_t n = strnlen(path, PAGE) + 1;
    if (n > PAGE) return -E2BIG;
    top -= n;
    aux[sizeof aux / sizeof *aux - 3] = (uintptr_t)memcpy(top, path, n);
    uintptr_t words[MAX_ARGS + 3];
    unsigned used = 1;
    for (unsigned group = 0; group < 2; group++) {
        char *const *list = group ? env : argv;
        for (; list && *list; list++) {
            if (used > MAX_ARGS) return -E2BIG;
            size_t bytes = strnlen(*list, STACK / 2) + 1;
            if (bytes > (size_t)(top - (char *)base) - STACK / 2) return -E2BIG;
            top -= bytes;
            words[used++] = (uintptr_t)memcpy(top, *list, bytes);
        }
        if (!group) words[0] = used - 1;
        words[used++] = 0;
    }
    size_t bytes = used * sizeof *words;
    uintptr_t sp = ((uintptr_t)top - bytes - sizeof aux) & -16ull;
    memcpy((void *)sp, words, bytes);
    memcpy((void *)(sp + bytes), aux, sizeof aux);
    *r = (registers){.rip = p->loader.entry ? p->loader.entry : p->app.entry,
                     .rsp = sp, .rflags = 0x202};
    return 0;
}

int load_program(registers *r, const char *path, char *const argv[], char *const env[])
{
    /* argvとenvが旧スタックを指す間は旧イメージを維持する。 */
    char absolute[4096];
    if (!path) return -EFAULT;
    if (!strcmp(path, "/proc/self/exe")) {
        registers link = {.rax = SYS_readlink, .rdi = (uintptr_t)path,
                          .rsi = (uintptr_t)absolute, .rdx = sizeof absolute};
        long count = file_call_linux(&link);
        if (count < 0) return count;
        if ((size_t)count >= sizeof absolute) return -ENAMETOOLONG;
        absolute[count] = 0;
        path = absolute;
    } else if (*path && *path != '/') {
        const char *dir = working_directory();
        int len = snprintf(absolute, sizeof absolute, "%s/%s", dir[1] ? dir : "", path);
        if (len < 0 || (size_t)len >= sizeof absolute) return -ENAMETOOLONG;
        path = absolute;
    }
    struct program next = {0};
    const struct lprs_start *init = launch_info();
    int rc;
    if (init->program_size) {
        if (current.app.base) return -ENOENT;
        const unsigned char *bytes = (const void *)LPRS_PACKED;
        rc = map_object(&next.app, bytes, init->program_size);
        if (!rc && next.app.interp[0])
            rc = map_object(&next.loader, bytes + ((init->program_size + 7u) & ~7u), init->loader_size);
    } else {
        rc = load(&next.app, path);
        if (!rc && next.app.interp[0]) rc = load(&next.loader, next.app.interp);
    }
    if (!rc && next.loader.interp[0]) rc = -ENOEXEC;
    if (!rc) rc = stack(&next, r, path, argv, env);
    if (rc) {
        release(&next);
        return rc;
    }
    publish_program(path, argv);
    files_exec();
    memory_exec();
    release(&current);
    current = next;
    thread_exec();
    signal_exec();
    identity.user.saved = identity.user.effective;
    identity.group.saved = identity.group.effective;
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
