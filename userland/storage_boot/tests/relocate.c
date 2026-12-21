#include "../src/relocate.h"
#include <assert.h>
#include <elf.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct fixture {
    Elf64_Ehdr header;
    Elf64_Phdr segments[2];
    Elf64_Dyn dynamic[4];
    Elf64_Rela relocation;
};

static struct fixture *make_image(void)
{
    struct fixture *f = calloc(1, sizeof *f);
    assert(f);
    f->header = (Elf64_Ehdr){
        .e_ident = {ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3, ELFCLASS64, ELFDATA2LSB},
        .e_type = ET_DYN, .e_machine = EM_X86_64, .e_phoff = offsetof(struct fixture, segments),
        .e_phnum = 2, .e_phentsize = sizeof(Elf64_Phdr),
    };
    f->segments[0] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = PF_R | PF_W,
        .p_filesz = sizeof *f, .p_memsz = sizeof *f + 16};
    f->segments[1] = (Elf64_Phdr){.p_type = PT_DYNAMIC,
        .p_offset = offsetof(struct fixture, dynamic), .p_filesz = sizeof f->dynamic,
        .p_memsz = sizeof f->dynamic};
    f->dynamic[0] = (Elf64_Dyn){DT_RELA, {.d_ptr = offsetof(struct fixture, relocation)}};
    f->dynamic[1] = (Elf64_Dyn){DT_RELASZ, {.d_val = sizeof f->relocation}};
    f->dynamic[2] = (Elf64_Dyn){DT_RELAENT, {.d_val = sizeof f->relocation}};
    f->relocation = (Elf64_Rela){sizeof *f, R_X86_64_RELATIVE, 42};
    return f;
}

static void reject(struct fixture *f)
{
    unsigned char *image = (void *)f;
    size_t size = sizeof *f;
    uint64_t bias;
    assert(prepare_root_elf(&image, &size, &bias) == -ENOEXEC);
    assert(image == (void *)f && size == sizeof *f);
    free(f);
}

int main(void)
{
    unsigned char *image = (void *)make_image();
    size_t size = sizeof(struct fixture);
    uint64_t bias, bss[2];
    assert(!prepare_root_elf(&image, &size, &bias));
    struct fixture *f = (void *)image;
    assert(size == 2 * sizeof *f + sizeof bss);
    memcpy(bss, image + f->segments[0].p_offset + sizeof *f, sizeof bss);
    assert(bss[0] == bias + 42 && bss[1] == 0);
    free(image);

    f = make_image();
    f->segments[0].p_flags = PF_R;
    reject(f);
    f = make_image();
    f->relocation.r_offset = UINT64_MAX;
    reject(f);
    f = make_image();
    f->relocation.r_info = R_X86_64_GLOB_DAT;
    reject(f);
    f = make_image();
    f->dynamic[0].d_un.d_ptr = sizeof *f - 1;
    reject(f);
    f = make_image();
    f->header.e_phoff = UINT64_MAX - 7;
    reject(f);
    return 0;
}
