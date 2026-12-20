#include "start.h"

/* 初期サービスは静的なELF64。動的リンクやLinuxの起動引数はここでは扱わない。 */
struct header {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t size, stride, count, rest[3];
};
struct segment {
    uint32_t type, flags;
    uint64_t offset, address, physical, filesz, memsz, align;
};
_Static_assert(sizeof(struct header) == 64 && sizeof(struct segment) == 56, "Invalid ELF layout");

static int map(int task, int fd, uint64_t base, uint64_t size, unsigned access)
{
    struct pacha_mapping region = {base, size, 0, access, access, PACHA_FIXED, fd == NONE, fd, 0};
    struct pacha_list list = {(uintptr_t)&region, 1};
    uint64_t address;
    return call(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, task, IN(list), OUT(address));
}

static int load_segment(int task, const struct segment *p, const unsigned char *data)
{
    uint64_t base = p->address & ~UINT64_C(4095);
    uint64_t size = ((p->address + p->memsz + 4095) & ~UINT64_C(4095)) - base;
    unsigned prot = PACHA_VM_READ | (p->flags & 2 ? PACHA_VM_WRITE : 0) |
                    (p->flags & 1 ? PACHA_VM_EXEC : 0);
    struct pacha_alloc a = {{NONE, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_MAP_EXEC}, size};
    int fd = call(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, NONE, IN(a), EMPTY);
    if (fd < 0)
        return fd;
    /* ゼロ初期化済みの共有元にファイル部分だけを書き込む。書込み窓を
     * 撤去してから実行権を公開し、準備用Taskに書込み可能な別名を残さない。 */
    struct pacha_range scratch = {0x40000000, size};
    int error = map(SELF, fd, scratch.address, size, PACHA_VM_READ | PACHA_VM_WRITE);
    if (!error) {
        volatile unsigned char *dest = (void *)(scratch.address + p->address - base);
        for (uint64_t j = 0; j < p->filesz; ++j)
            dest[j] = data[p->offset + j];
        error = call(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, IN(scratch), EMPTY);
    }
    if (!error)
        error = map(task, fd, base, size, prot);
    close_fd(fd);
    return error;
}

int load_elf(const unsigned char *data, uint64_t length, struct pacha_replace *image)
{
    const struct header *h = (const void *)data;
    if (length < sizeof *h || (uintptr_t)data % 8 || h->ident[0] != 127 || h->ident[1] != 'E' ||
        h->ident[2] != 'L' || h->ident[3] != 'F' || h->ident[4] != 2 || h->ident[5] != 1 ||
        h->type != 2 || h->machine != 62 || h->version != 1 || h->size != sizeof *h ||
        h->stride != sizeof(struct segment) || h->phoff % 8 || h->phoff > length ||
        h->count > (length - h->phoff) / h->stride)
        return PACHA_INVALID;
    struct pacha_new_task create = {{NONE, 0, PACHA_R_MAP | PACHA_R_CONTROL}, {0, 0}};
    int task = call(PACHA_SYS_TASK, PACHA_TASK_CREATE, SELF, IN(create), EMPTY);
    if (task < 0)
        return task;
    int error = PACHA_INVALID;
    int executable = 0;
    const struct segment *segments = (const void *)(data + h->phoff);
    for (unsigned i = 0; i < h->count; ++i) {
        const struct segment *p = &segments[i];
        if (p->type == 2 || p->type == 3)
            goto invalid;
        if (p->type != 1)
            continue;
        if (p->offset > length || p->filesz > length - p->offset || p->filesz > p->memsz ||
            p->address < 4096 || p->address >= (1ull << 47) || p->memsz > (1ull << 47) - p->address ||
            !(p->flags & 4) || (p->flags & 3) == 3)
            goto invalid;
        if (!p->memsz)
            continue;
        if ((p->flags & 1) && h->entry >= p->address && h->entry - p->address < p->filesz)
            executable = 1;
        error = load_segment(task, p, data);
        if (error)
            goto failed;
    }
    if (!executable)
        goto invalid;
    error = map(task, NONE, 0x7f0000, 65536, PACHA_VM_READ | PACHA_VM_WRITE);
    if (error)
        goto failed;
    *image = (struct pacha_replace){.image = task, .context = {
        .rip = h->entry, .rsp = 0x800000 - 8, .rflags = 0x202}};
    return 0;
invalid:
    error = PACHA_INVALID;
failed:
    close_fd(task);
    return error;
}
