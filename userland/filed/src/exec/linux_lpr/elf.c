#include "internal.h"

#include <patch_scan.h>
#include "filed/code_ranges.h"
#include <stdlib.h>
#include <string.h>

int lpr_exec_validate_elf(const lpr_exec_image_t *image)
{
    if (image == NULL || image->bytes == NULL || image->size < LPR_EXEC_EHDR_BYTES) {
        return -22;
    }
    const unsigned char *bytes = image->bytes;
    if (bytes[0] != 0x7f || bytes[1] != 'E' || bytes[2] != 'L' || bytes[3] != 'F') {
        return -8;
    }
    if (bytes[4] != LPR_EXEC_ELF_CLASS_64 || bytes[5] != LPR_EXEC_ELF_DATA_LSB ||
        bytes[6] != LPR_EXEC_ELF_VERSION_CURRENT) {
        return -8;
    }
    const uint16_t e_type = lpr_exec_rd16(bytes + 16);
    const uint16_t e_machine = lpr_exec_rd16(bytes + 18);
    const uint32_t e_version = lpr_exec_rd32(bytes + 20);
    const uint64_t e_phoff = lpr_exec_rd64(bytes + 32);
    const uint16_t e_phentsize = lpr_exec_rd16(bytes + 54);
    const uint16_t e_phnum = lpr_exec_rd16(bytes + 56);
    if ((e_type != LPR_EXEC_ELF_TYPE_EXEC && e_type != LPR_EXEC_ELF_TYPE_DYN) ||
        e_machine != LPR_EXEC_ELF_MACHINE_X86_64 || e_version != LPR_EXEC_ELF_VERSION_CURRENT ||
        e_phentsize < LPR_EXEC_PHDR_BYTES || e_phnum == 0) {
        return -8;
    }
    if (e_phoff > image->size || (uint64_t)e_phentsize * e_phnum > image->size - e_phoff) {
        return -8;
    }
    return 0;
}

int lpr_exec_get_interp_path(const lpr_exec_image_t *image, char *out_path, size_t out_size)
{
    if (out_path == NULL || out_size == 0) {
        return -22;
    }
    out_path[0] = '\0';
    int status = lpr_exec_validate_elf(image);
    if (status != 0) {
        return status;
    }
    const unsigned char *bytes = image->bytes;
    const uint64_t e_phoff = lpr_exec_rd64(bytes + 32);
    const uint16_t e_phentsize = lpr_exec_rd16(bytes + 54);
    const uint16_t e_phnum = lpr_exec_rd16(bytes + 56);
    for (uint16_t i = 0; i < e_phnum; ++i) {
        const unsigned char *ph = bytes + e_phoff + (uint64_t)i * e_phentsize;
        if (lpr_exec_rd32(ph) != LPR_EXEC_PT_INTERP) {
            continue;
        }
        const uint64_t p_offset = lpr_exec_rd64(ph + 8);
        const uint64_t p_filesz = lpr_exec_rd64(ph + 32);
        if (out_path[0] != '\0' || p_filesz == 0 || p_filesz >= out_size ||
            p_filesz > LPR_EXEC_MAX_INTERP_BYTES || p_offset > image->size ||
            p_filesz > image->size - p_offset || image->bytes[p_offset + p_filesz - 1u] != '\0') {
            return -8;
        }
        memcpy(out_path, image->bytes + p_offset, (size_t)p_filesz);
        if (out_path[0] != '/') {
            return -8;
        }
    }
    return 0;
}

int lpr_exec_meta_get_interp_path(filed_runtime_t *runtime,
                                  const lpr_exec_file_t *file,
                                  const lpr_exec_meta_t *meta,
                                  char *out_path,
                                  size_t out_size)
{
    if (out_path == NULL || out_size == 0) {
        return -22;
    }
    out_path[0] = '\0';
    if (runtime == NULL || file == NULL || meta == NULL || meta->phdrs == NULL) {
        return -22;
    }
    if (meta->interp_path[0] != '\0') {
        const size_t cached_len = strnlen(meta->interp_path, sizeof(meta->interp_path));
        if (cached_len == 0 || cached_len >= out_size || cached_len >= sizeof(meta->interp_path)) {
            return -8;
        }
        memcpy(out_path, meta->interp_path, cached_len + 1u);
        return 0;
    }
    for (uint16_t i = 0; i < meta->phnum; ++i) {
        const unsigned char *ph = meta->phdrs + (uint64_t)i * meta->phent;
        if (lpr_exec_rd32(ph) != LPR_EXEC_PT_INTERP) {
            continue;
        }
        const uint64_t p_offset = lpr_exec_rd64(ph + 8);
        const uint64_t p_filesz = lpr_exec_rd64(ph + 32);
        if (out_path[0] != '\0' || p_filesz == 0 || p_filesz >= out_size ||
            p_filesz > LPR_EXEC_MAX_INTERP_BYTES || p_offset > file->size ||
            p_filesz > file->size - p_offset) {
            return -8;
        }
        int status =
            lpr_exec_read_file_range(runtime, file, p_offset, (unsigned char *)out_path, p_filesz);
        if (status != 0) {
            out_path[0] = '\0';
            return status;
        }
        if (out_path[p_filesz - 1u] != '\0' || out_path[0] != '/') {
            out_path[0] = '\0';
            return -8;
        }
    }
    return 0;
}

int lpr_exec_image_find_section(const lpr_exec_image_t *image,
                                const char *name,
                                uint64_t *out_offset,
                                uint64_t *out_size)
{
    if (name == NULL || out_offset == NULL || out_size == NULL) {
        return -22;
    }
    *out_offset = 0;
    *out_size = 0;
    int status = lpr_exec_validate_elf(image);
    if (status != 0) {
        return status;
    }
    const unsigned char *bytes = image->bytes;
    const uint64_t e_shoff = lpr_exec_rd64(bytes + 40);
    const uint16_t e_shentsize = lpr_exec_rd16(bytes + 58);
    const uint16_t e_shnum = lpr_exec_rd16(bytes + 60);
    const uint16_t e_shstrndx = lpr_exec_rd16(bytes + 62);
    if (e_shoff == 0 || e_shnum == 0) {
        return -2;
    }
    if (e_shentsize < LPR_EXEC_SHDR_BYTES || e_shstrndx >= e_shnum || e_shoff > image->size ||
        (uint64_t)e_shentsize * e_shnum > image->size - e_shoff) {
        return -8;
    }

    const unsigned char *shstr = bytes + e_shoff + (uint64_t)e_shstrndx * e_shentsize;
    const uint64_t shstr_offset = lpr_exec_rd64(shstr + 24);
    const uint64_t shstr_size = lpr_exec_rd64(shstr + 32);
    if (shstr_offset > image->size || shstr_size > image->size - shstr_offset) {
        return -8;
    }
    const char *names = (const char *)(const void *)(bytes + shstr_offset);
    const size_t name_bytes = strlen(name) + 1;
    for (uint16_t i = 0; i < e_shnum; ++i) {
        const unsigned char *sh = bytes + e_shoff + (uint64_t)i * e_shentsize;
        const uint32_t sh_name = lpr_exec_rd32(sh);
        const uint64_t sh_offset = lpr_exec_rd64(sh + 24);
        const uint64_t sh_size = lpr_exec_rd64(sh + 32);
        /* The whole name, NUL included, must lie inside the string table. */
        if (sh_name >= shstr_size || name_bytes > shstr_size - sh_name ||
            memcmp(names + sh_name, name, name_bytes) != 0) {
            continue;
        }
        if (sh_offset > image->size || sh_size > image->size - sh_offset) {
            return -8;
        }
        *out_offset = sh_offset;
        *out_size = sh_size;
        return 0;
    }
    return -2;
}

int lpr_exec_image_find_text_section(const lpr_exec_image_t *image,
                                     uint64_t *out_offset,
                                     uint64_t *out_size)
{
    /* A stripped image without .text is scanned without a code hint. */
    const int status = lpr_exec_image_find_section(image, ".text", out_offset, out_size);
    return status == -2 ? 0 : status;
}

int lpr_exec_image_find_symbol(const lpr_exec_image_t *image,
                               const char *symbol,
                               uint64_t *out_value)
{
    if (image == NULL || image->bytes == NULL || symbol == NULL || out_value == NULL) {
        return -22;
    }
    *out_value = 0;
    if (image->size < LPR_EXEC_EHDR_BYTES) {
        return -8;
    }
    const unsigned char *bytes = image->bytes;
    const uint64_t e_shoff = lpr_exec_rd64(bytes + 40);
    const uint16_t e_shentsize = lpr_exec_rd16(bytes + 58);
    const uint16_t e_shnum = lpr_exec_rd16(bytes + 60);
    if (e_shoff == 0 || e_shentsize < LPR_EXEC_SHDR_BYTES || e_shnum == 0 ||
        e_shoff > image->size || (uint64_t)e_shentsize * e_shnum > image->size - e_shoff) {
        return -8;
    }
    for (uint16_t i = 0; i < e_shnum; ++i) {
        const unsigned char *sh = bytes + e_shoff + (uint64_t)i * e_shentsize;
        const uint32_t sh_type = lpr_exec_rd32(sh + 4);
        if (sh_type != LPR_EXEC_SHT_SYMTAB && sh_type != LPR_EXEC_SHT_DYNSYM) {
            continue;
        }
        const uint64_t sh_offset = lpr_exec_rd64(sh + 24);
        const uint64_t sh_size = lpr_exec_rd64(sh + 32);
        const uint32_t sh_link = lpr_exec_rd32(sh + 40);
        const uint64_t sh_entsize = lpr_exec_rd64(sh + 56);
        if (sh_entsize < LPR_EXEC_SYM_BYTES || sh_link >= e_shnum || sh_offset > image->size ||
            sh_size > image->size - sh_offset) {
            return -8;
        }
        const unsigned char *str_sh = bytes + e_shoff + (uint64_t)sh_link * e_shentsize;
        const uint64_t str_offset = lpr_exec_rd64(str_sh + 24);
        const uint64_t str_size = lpr_exec_rd64(str_sh + 32);
        if (str_offset > image->size || str_size > image->size - str_offset) {
            return -8;
        }
        const char *strings = (const char *)(const void *)(bytes + str_offset);
        const uint64_t count = sh_size / sh_entsize;
        for (uint64_t j = 0; j < count; ++j) {
            const unsigned char *sym = bytes + sh_offset + j * sh_entsize;
            const uint32_t st_name = lpr_exec_rd32(sym);
            if (st_name >= str_size) {
                continue;
            }
            /* The whole name, NUL included, must lie inside the table. */
            const size_t symbol_bytes = strlen(symbol) + 1;
            if (symbol_bytes > str_size - st_name ||
                memcmp(strings + st_name, symbol, symbol_bytes) != 0) {
                continue;
            }
            {
                *out_value = lpr_exec_rd64(sym + 8);
                return 0;
            }
        }
    }
    return -2;
}

struct exec_code_reader {
    const lpr_exec_image_t *image;
};

static int exec_code_read(void *raw, uint64_t file_offset, uint8_t *destination, size_t length)
{
    const struct exec_code_reader *reader = raw;
    if (file_offset > reader->image->size || length > reader->image->size - file_offset)
        return -5;
    memcpy(destination, reader->image->bytes + file_offset, length);
    return 0;
}

struct exec_ambiguous_context {
    const filed_rx_code_ranges_t *code;
    uint64_t base;
};

static int exec_candidate_outside_code(void *raw, uint64_t offset)
{
    const struct exec_ambiguous_context *context = raw;
    if (offset > UINT64_MAX - context->base)
        return 0;
    return filed_rx_code_ranges_outside(context->code, context->base + offset);
}

int lpr_exec_patch_syscalls(const lpr_exec_image_t *image,
                            uint64_t file_offset,
                            unsigned char *bytes,
                            uint64_t size,
                            uint64_t *out_patched)
{
    if (image == NULL || bytes == NULL || out_patched == NULL) {
        return -22;
    }
    *out_patched = 0;
    if (size > SIZE_MAX)
        return -75;
    if (size == 0)
        return 0;
    unsigned char *original = malloc((size_t)size);
    if (original == NULL)
        return -12;
    memcpy(original, bytes, (size_t)size);
    /* Prove candidates locally first. A successful conservative scan agrees
     * with a successful full walk: among its 16 starting offsets is a real
     * boundary of that walk (x86 instructions are <=15 bytes). Unanimous
     * SITE/INTERIOR classification therefore cannot contradict the full walk.
     * If the full walk would fail elsewhere, its previous conservative retry
     * would produce this same result. Ambiguity still falls back to the known
     * section-boundary walk, then the unchanged independent FDE proof.
     * This avoids decoding a large text with only interior 0f05 byte pairs. */
    lpr_patch_scan_result_t result;
    int status = lpr_patch_scan_syscalls(bytes, size, 0, &result);
    if (status != 0) {
        /* The conservative proof may be ambiguous where the known section
         * boundary gives one valid stream. Restore immutable input before
         * that walk; failed scans must never feed patched bytes to a retry. */
        memcpy(bytes, original, (size_t)size);
        status = lpr_patch_scan_syscalls(bytes, size, LPR_PATCH_SCAN_START_BOUNDARY, &result);
    }
    if (status != 0) {
        /* As for RX manifests: only a candidate outside every .eh_frame FDE
         * may be treated as data. Images without FDEs keep rejecting. */
        struct exec_code_reader reader = {image};
        filed_rx_code_ranges_t code;
        if (filed_rx_code_ranges_load(exec_code_read, &reader, image->size, &code) == 0) {
            struct exec_ambiguous_context context = {&code, file_offset};
            memcpy(bytes, original, (size_t)size);
            status = lpr_patch_scan_syscalls_resolved(
                bytes, size, 0, exec_candidate_outside_code, &context, &result);
            filed_rx_code_ranges_free(&code);
        }
    }
    if (status != 0)
        memcpy(bytes, original, (size_t)size);
    free(original);
    if (status != 0)
        return -8;
    *out_patched = result.patched_sites;
    return 0;
}
