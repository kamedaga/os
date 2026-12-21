#include "relocate.h"
#include <elf.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* 相対再配置だけを使う静的PIE向け。動的リンカを必要とするELFは実行しない。 */
static int contains(uint64_t start, uint64_t length, uint64_t pos, uint64_t bytes)
{
    return pos >= start && bytes <= length && pos - start <= length - bytes;
}

static int relocate(const unsigned char *image, Elf64_Phdr *out, unsigned char *copy,
                    uint64_t address, uint64_t bytes, uint64_t bias)
{
    const Elf64_Ehdr *h = (const void *)image;
    const Elf64_Phdr *ph = (const void *)(image + h->e_phoff);
    const unsigned char *table = NULL;
    for (size_t i = 0; i < h->e_phnum; ++i) {
        if (ph[i].p_type == PT_LOAD && contains(ph[i].p_vaddr, ph[i].p_filesz, address, bytes))
            table = image + ph[i].p_offset + (address - ph[i].p_vaddr);
    }
    if (!table || bytes % sizeof(Elf64_Rela)) return -ENOEXEC;
    for (size_t at = 0; at < bytes; at += sizeof(Elf64_Rela)) {
        Elf64_Rela r;
        memcpy(&r, table + at, sizeof r);
        if (r.r_info != R_X86_64_RELATIVE || (uint64_t)r.r_addend > UINT64_MAX - bias) return -ENOEXEC;
        size_t i = 0;
        for (; i < h->e_phnum; ++i) {
            if (out[i].p_type != PT_LOAD || !(out[i].p_flags & PF_W) ||
                !contains(out[i].p_vaddr, out[i].p_filesz, r.r_offset, 8)) continue;
            uint64_t value = bias + r.r_addend;
            memcpy(copy + out[i].p_offset + (r.r_offset - out[i].p_vaddr), &value, sizeof value);
            break;
        }
        if (i == h->e_phnum) return -ENOEXEC;
    }
    return 0;
}

int prepare_root_elf(unsigned char **image, size_t *size, uint64_t *bias)
{
    const Elf64_Ehdr *h = (const void *)*image;
    if (*size < sizeof *h || memcmp(h->e_ident, ELFMAG, SELFMAG) ||
        h->e_ident[EI_CLASS] != ELFCLASS64 || h->e_ident[EI_DATA] != ELFDATA2LSB ||
        h->e_machine != EM_X86_64) return -ENOEXEC;
    *bias = 0;
    if (h->e_type == ET_EXEC) return 0;
    if (h->e_type != ET_DYN || h->e_phentsize != sizeof(Elf64_Phdr) ||
        h->e_phoff % 8 || h->e_phoff < sizeof *h ||
        !contains(0, *size, h->e_phoff, sizeof(Elf64_Phdr) * h->e_phnum)) return -ENOEXEC;
    const Elf64_Phdr *ph = (const void *)(*image + h->e_phoff);
    uint64_t base = UINT64_MAX, address = 0, bytes = 0;
    size_t total = *size;
    for (size_t i = 0; i < h->e_phnum; ++i) {
        const Elf64_Phdr *p = ph + i;
        if (p->p_type == PT_INTERP) return -ENOEXEC;
        if (p->p_type != PT_LOAD && p->p_type != PT_DYNAMIC) continue;
        if (!contains(0, *size, p->p_offset, p->p_filesz) || p->p_filesz > p->p_memsz)
            return -ENOEXEC;
        if (p->p_type == PT_LOAD) {
            if (p->p_vaddr < base) base = p->p_vaddr & ~UINT64_C(4095);
            if (p->p_flags & PF_W) {
                if (p->p_memsz > (1ul << 30) || total > SIZE_MAX - p->p_memsz) return -ENOEXEC;
                total += p->p_memsz;
            }
            continue;
        }
        if (p->p_filesz % sizeof(Elf64_Dyn)) return -ENOEXEC;
        for (size_t j = 0; j < p->p_filesz; j += sizeof(Elf64_Dyn)) {
            Elf64_Dyn d;
            memcpy(&d, *image + p->p_offset + j, sizeof d);
            if (d.d_tag == DT_NULL) break;
            if (d.d_tag == DT_NEEDED || d.d_tag == DT_REL || d.d_tag == DT_JMPREL) return -ENOEXEC;
            if (d.d_tag == DT_RELA) address = d.d_un.d_ptr;
            if (d.d_tag == DT_RELASZ) bytes = d.d_un.d_val;
            if (d.d_tag == DT_RELAENT && d.d_un.d_val != sizeof(Elf64_Rela)) return -ENOEXEC;
        }
    }
    if (base >= 0x20000000) return -ENOEXEC;
    *bias = 0x20000000 - base;
    if (!bytes) return 0;
    /* 書込み可能な部分だけを別領域に展開し、BSSも再配置先にできるようにする。
     * 再配置表と検査済みのヘッダーは元のイメージから読み続ける。 */
    unsigned char *copy = calloc(1, total);
    if (!copy) return -ENOMEM;
    memcpy(copy, *image, *size);
    Elf64_Phdr *out = (void *)(copy + h->e_phoff);
    size_t next = *size;
    for (size_t i = 0; i < h->e_phnum; ++i) {
        if (ph[i].p_type != PT_LOAD || !(ph[i].p_flags & PF_W)) continue;
        memcpy(copy + next, *image + ph[i].p_offset, ph[i].p_filesz);
        out[i].p_offset = next;
        out[i].p_filesz = ph[i].p_memsz;
        next += ph[i].p_memsz;
    }
    int rc = relocate(*image, out, copy, address, bytes, *bias);
    if (rc) {
        free(copy);
        return rc;
    }
    free(*image);
    *image = copy;
    *size = total;
    return 0;
}
