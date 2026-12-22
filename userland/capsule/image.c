#include "cli.h"
#include <elf.h>
#include <sys/stat.h>
#include <unistd.h>

/* 実行ファイルは依頼者自身のFileD権限で読む。管理者にはパスを開かせない。 */
struct cap_image *add_service(const char *name, const char *path)
{
    unsigned index = 0;
    while (index < CAP_SERVICES && plan->images[index].name[0]) {
        if (!strcmp(plan->images[index].name, name)) fail("duplicate service");
        ++index;
    }
    if (index == CAP_SERVICES) fail("too many services");
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END)) fail("cannot open service image");
    long size = ftell(f);
    used = (used + 7) & ~(size_t)7;
    if (size <= 0 || (size_t)size > CAP_MAX_BYTES - used) fail("invalid image size");
    rewind(f);
    plan = realloc(plan, used + size);
    if (!plan || fread((char *)plan + used, 1, size, f) != (size_t)size) fail("image read failed");
    fclose(f);
    struct cap_image *image = &plan->images[index];
    copy_name(image->name, name);
    image->offset = used;
    image->size = size;
    used += size;
    return image;
}

/* FileDを渡さない環境では呼出元の権限で実行イメージを解決する。
 * インタプリタ以外の共有ライブラリは実行時に追加で開けない。 */
static size_t append(const char *path)
{
    struct stat st;
    if (access(path, X_OK) || stat(path, &st) || !S_ISREG(st.st_mode)) fail("not executable");
    if (st.st_size <= 0 || (uint64_t)st.st_size > CAP_MAX_BYTES - used) fail("invalid ELF size");
    FILE *f = fopen(path, "rb");
    if (!f) fail("cannot open executable");
    size_t size = st.st_size;
    plan = realloc(plan, used + size);
    if (!plan || fread((char *)plan + used, 1, size, f) != size) fail("cannot read executable");
    fclose(f);
    used += size;
    return size;
}

void pack_program(void)
{
    char path[256];
    strcpy(path, plan->program);
    size_t start = (used + 7) & ~(size_t)7;
    used = start;
    size_t size = append(path);
    plan->program_offset = start;
    plan->program_size = size;
    const unsigned char *data = (const void *)((char *)plan + start);
    const Elf64_Ehdr *h = (const void *)data;
    if (size < sizeof *h || memcmp(h->e_ident, ELFMAG, SELFMAG) ||
        h->e_phoff > size || h->e_phoff % 8 || h->e_phentsize != sizeof(Elf64_Phdr) ||
        h->e_phnum > (size - h->e_phoff) / sizeof(Elf64_Phdr)) fail("invalid ELF");
    const Elf64_Phdr *ph = (const void *)(data + h->e_phoff);
    for (unsigned i = 0; i < h->e_phnum; ++i) {
        if (ph[i].p_type != PT_INTERP) continue;
        size_t off = ph[i].p_offset, len = ph[i].p_filesz;
        if (off > size || len > size - off || len < 2 || len > sizeof path ||
            data[off] != '/' || data[off + len - 1]) fail("invalid ELF interpreter");
        memcpy(path, data + off, len);
        used = (used + 7) & ~(size_t)7;
        size_t loader = append(path);
        plan->loader_size = loader;
        break;
    }
}
