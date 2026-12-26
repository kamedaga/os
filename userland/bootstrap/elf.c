#include "start.h"
#include <pachaos/start.h>

/* ELF64の静的実行形式と自己再配置するPIEを扱う。PT_INTERPは受け付けない。 */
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

static int map_region(int task, int fd, uint64_t base, uint64_t size, unsigned access,
                      unsigned placement, unsigned private_copy, uint64_t *address)
{
    struct pacha_mapping region = {base, size, 0, access, access, placement, private_copy, fd, 0};
    struct pacha_list list = {(uintptr_t)&region, 1};
    return call(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, task, IN(list), OUT(*address));
}

static int map(int task, int fd, uint64_t base, uint64_t size, unsigned access)
{
    uint64_t address;
    /* 書込み用の一時窓だけが共有元を更新する。初期スタックや.dataを
     * 共有のまま渡すと、clone後に親子が同じ変数や戻り番地を上書きする。 */
    return map_region(task, fd, base, size, access, PACHA_FIXED, 1, &address);
}

static int load_bytes(int self, int task, int factory, uint64_t address, uint64_t memsz, unsigned prot,
                      const unsigned char *data, uint64_t filesz, int *cached)
{
    uint64_t base = address & ~UINT64_C(4095);
    uint64_t size = ((address + memsz + 4095) & ~UINT64_C(4095)) - base;
    if (cached && *cached != NONE)
        return map(task, *cached, base, size, prot);
    struct pacha_alloc a = {{factory, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_MAP_EXEC}, size};
    int fd = call(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, NONE, IN(a), EMPTY);
    if (fd < 0)
        return fd;
    /* ゼロ初期化済みの共有元にファイル部分だけを書き込む。書込み窓を
     * 撤去してから実行権を公開し、準備用Taskに書込み可能な別名を残さない。 */
    struct pacha_range scratch = {0x40000000, size};
    /* 親が同時に複数のELFをロードしても、既存の写像と重ならない空き領域を使う。 */
    int error = map_region(self, fd, scratch.address, size, PACHA_VM_READ | PACHA_VM_WRITE,
                           PACHA_HINT, 0, &scratch.address);
    if (!error) {
        unsigned char *dest = (void *)(scratch.address + address - base);
        __asm__ volatile ("rep movsb" : "+D"(dest), "+S"(data), "+c"(filesz) : : "memory");
        error = call(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, self, IN(scratch), EMPTY);
    }
    if (!error)
        error = map(task, fd, base, size, prot);
    if (!error && cached)
        *cached = fd;
    else
        close_fd(fd);
    return error;
}

/* 呼出側が所有する未起動Taskへロードする。失敗時はTaskごと破棄する。 */
static int load_segments(int self, int task, int factory, const unsigned char *data, uint64_t length,
                         uint64_t bias, uint64_t *entry, uint64_t *phdr,
                         int *readonly, unsigned capacity)
{
    const struct header *h = (const void *)data;
    if (length < sizeof *h || (uintptr_t)data % 8 || h->ident[0] != 127 || h->ident[1] != 'E' ||
        h->ident[2] != 'L' || h->ident[3] != 'F' || h->ident[4] != 2 || h->ident[5] != 1 ||
        h->type != (bias ? 3 : 2) || bias >= (1ull << 47) || bias % 4096 ||
        h->machine != 62 || h->version != 1 || h->size != sizeof *h ||
        h->stride != sizeof(struct segment) || h->phoff % 8 || h->phoff > length ||
        h->count > (length - h->phoff) / h->stride)
        return PACHA_INVALID;
    int executable = 0;
    const struct segment *segments = (const void *)(data + h->phoff);
    for (unsigned i = 0; i < h->count; ++i) {
        const struct segment *p = &segments[i];
        if ((!bias && p->type == 2) || p->type == 3)
            return PACHA_INVALID;
        if (p->type != 1)
            continue;
        if (p->offset > length || p->filesz > length - p->offset || p->filesz > p->memsz ||
            p->address >= (1ull << 47) - bias || p->address + bias < 4096 ||
            p->memsz > (1ull << 47) - bias - p->address ||
            (p->align > 1 && ((p->align & (p->align - 1)) || bias % p->align)) ||
            !(p->flags & 4) || (p->flags & 3) == 3)
            return PACHA_INVALID;
        if (!p->memsz)
            continue;
        if ((p->flags & 1) && h->entry >= p->address && h->entry - p->address < p->filesz)
            executable = 1;
        /* TLS初期化が参照するのは子の写像内にあるプログラムヘッダー全体。 */
        if (h->phoff >= p->offset &&
            h->phoff + h->count * sizeof *p <= p->offset + p->filesz)
            *phdr = bias + p->address + (h->phoff - p->offset);
        unsigned prot = PACHA_VM_READ;
        if (p->flags & 2) prot |= PACHA_VM_WRITE;
        if (p->flags & 1) prot |= PACHA_VM_EXEC;
        /* 書込み可能なデータとスタックは毎回新規に作る。キャッシュが
         * 満杯でも残りのセグメントは通常どおり読み込める。 */
        int *cached = 0;
        if (!(prot & PACHA_VM_WRITE) && capacity) {
            cached = readonly++;
            --capacity;
        }
        int error = load_bytes(self, task, factory, bias + p->address, p->memsz, prot,
                               data + p->offset, p->filesz, cached);
        if (error) return error;
    }
    if (!executable) return PACHA_INVALID;
    *entry = bias + h->entry;
    return 0;
}

/* LPR が後から配置する固定番地の Linux ELF に低位アドレスを残す。 */
static const uint64_t STACK_HINT = UINT64_C(0x400000000000);
enum { STACK_SIZE = 65536, RW = PACHA_VM_READ | PACHA_VM_WRITE };

/* crt1はC関数の呼出規約とは異なり、16バイト境界のRSPからargcを読む。
 * 補助ベクタのポインタは全て子の仮想アドレスにする。 */
int load_static_at(int self, int task, int factory, const char *program, const unsigned char *data,
                   uint64_t length, uint64_t bias, unsigned file_port, struct pacha_context *context,
                   int *readonly, unsigned capacity)
{
    uint64_t entry, phdr = 0;
    int error = load_segments(self, task, factory, data, length, bias, &entry, &phdr, readonly, capacity);
    if (error) return error;
    if (!phdr) return PACHA_INVALID;

    const struct header *h = (const void *)data;
    enum { AT_PHDR = 3, AT_PHENT = 4, AT_PHNUM = 5, AT_PAGESZ = 6,
           AT_ENTRY = 9, AT_RANDOM = 25, AT_EXECFN = 31 };
    struct stack {
        uint64_t argc, argv[2], envp[1];
        uint64_t aux[9][2];
        char name[256];
        unsigned char random[16];
    };
    _Static_assert(sizeof(struct stack) % 16 == 0 && sizeof(struct stack) <= 4096,
                   "Invalid initial stack layout");
    /* 大きなELFが既定位置に重なる場合は、スタック全体が収まる空き領域を選ぶ。
     * 最上位の1ページだけを後で初期値入りの私有写像に置き換える。 */
    uint64_t base;
    error = map_region(task, NONE, STACK_HINT - STACK_SIZE, STACK_SIZE, RW,
                       PACHA_HINT, 1, &base);
    if (error) return error;
    uint64_t sp = base + STACK_SIZE - sizeof(struct stack);
    uint64_t name = sp + __builtin_offsetof(struct stack, name);
    struct stack stack = {
        .argc = 1, .argv = {name, 0},
        .aux = {{AT_PHDR, phdr}, {AT_PHENT, h->stride}, {AT_PHNUM, h->count},
                {AT_PAGESZ, 4096}, {AT_ENTRY, entry}, {AT_EXECFN, name}},
    };
    for (unsigned i = 0; ; ++i) {
        if (i == sizeof stack.name) return PACHA_LIMIT;
        stack.name[i] = program[i];
        if (!program[i]) break;
    }
    /* 乱数源のないCPUではAT_RANDOMを省き、musl自身の代替経路を使う。 */
    struct pacha_value count = {sizeof stack.random};
    int n = call(PACHA_SYS_SYSTEM, PACHA_SYSTEM_RANDOM, NONE, IN(count), OUT(stack.random));
    if (n == sizeof stack.random) {
        stack.aux[6][0] = AT_RANDOM;
        stack.aux[6][1] = sp + __builtin_offsetof(struct stack, random);
    } else if (n != PACHA_AGAIN) {
        return n < 0 ? n : PACHA_IO_ERROR;
    }
    if (file_port) {
        unsigned i = n == sizeof stack.random ? 7 : 6;
        stack.aux[i][0] = AT_PACHA_FILED;
        stack.aux[i][1] = file_port;
    }
    struct pacha_range top = {base + STACK_SIZE - 4096, 4096};
    error = call(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, task, IN(top), EMPTY);
    if (error) return error;
    error = load_bytes(self, task, factory, sp, sizeof stack, RW, (const unsigned char *)&stack, sizeof stack, 0);
    if (!error) *context = (struct pacha_context){.rip = entry, .rsp = sp, .rflags = 0x202};
    return error;
}

int load_static(int self, int task, const char *program, const unsigned char *data,
                uint64_t length, struct pacha_context *context)
{
    return load_static_at(self, task, NONE, program, data, length, 0, 0, context, 0, 0);
}

int load_readonly(int self, int task, int factory, uint64_t address, const void *data, uint64_t size)
{
    if (!data || !size || !address || address % 4096 || address >= (1ull << 47) ||
        size > (1ull << 47) - address) return PACHA_INVALID;
    return load_bytes(self, task, factory, address, size, PACHA_VM_READ, data, size, 0);
}
