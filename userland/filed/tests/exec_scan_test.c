/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <elf.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <patch_scan.h>
#include <personality/zpoline_opcodes.h>

static void plan_boundaries(void)
{
    /* A syscall in the last bit and one beyond it must both get patched.
     * A later decode failure must leave even the first site intact. */
    unsigned char code[3 * 2049 + 1], original[sizeof code];
    lpr_patch_scan_result_t scan;
    for (size_t count = 2048; count <= 2049; ++count) {
        size_t size = count * 3;
        for (size_t i = 0; i < size; i += 3) {
            code[i] = 0x0f;
            code[i + 1] = 0x05;
            code[i + 2] = 0x90;
        }
        code[size] = 0x06;
        memcpy(original, code, size + 1);
        assert(lpr_patch_scan_syscalls(code, size + 1, LPR_PATCH_SCAN_START_BOUNDARY, &scan));
        assert(scan.failed_sites == 1 && !scan.patched_sites && !memcmp(code, original, size + 1));
        assert(!lpr_patch_scan_syscalls(code, size, LPR_PATCH_SCAN_START_BOUNDARY, &scan));
        assert(scan.patched_sites == count && !scan.failed_sites && !scan.skipped_sites);
        for (size_t i = 0; i < size; i += 3) {
            assert(code[i] == LPR_ZPOLINE_PATCH_TO0 && code[i + 1] == LPR_ZPOLINE_PATCH_TO1);
            assert(code[i + 2] == 0x90);
        }
    }

    /* The raw pair in MOV is data. The trailing syscall lacks a successor. */
    unsigned char mixed[] = {0x0f, 0x05, 0xb8, 0x0f, 0x05, 0, 0, 0x0f, 0x05};
    memcpy(original, mixed, sizeof mixed);
    assert(!lpr_patch_scan_syscalls(mixed, sizeof mixed, 0, &scan));
    assert(scan.patched_sites == 1 && scan.skipped_sites == 1);
    assert(!memcmp(mixed + 2, original + 2, sizeof mixed - 2));

    /* More raw pairs than plan bits, all inside MOV immediates. */
    unsigned char immediates[5 * 2049];
    const unsigned char mov[] = {0xb8, 0x0f, 0x05, 0, 0};
    for (size_t i = 0; i < sizeof immediates; i += sizeof mov)
        memcpy(immediates + i, mov, sizeof mov);
    assert(!lpr_patch_scan_syscalls(immediates, sizeof immediates,
                                    LPR_PATCH_SCAN_START_BOUNDARY, &scan));
    assert(!scan.patched_sites && !scan.skipped_sites && !scan.failed_sites);
    for (size_t i = 0; i < sizeof immediates; i += sizeof mov)
        assert(!memcmp(immediates + i, mov, sizeof mov));
}

/* Mirrors lpr_exec_image_t in src/exec/linux_lpr/internal.h. */
typedef struct lpr_exec_image { unsigned char *bytes; uint64_t size; } lpr_exec_image_t;
int lpr_exec_patch_syscalls(const lpr_exec_image_t *, uint64_t, unsigned char *,
                            uint64_t, uint64_t *);

int main(int argc, char **argv)
{
    plan_boundaries();
    unsigned char code[320], expected[320];
    memset(code, 0x90, sizeof(code));
    code[0] = 0x06; /* Invalid as a long-mode instruction; inline assembler data. */
    code[300] = 0xb8;
    code[301] = 39;
    code[302] = code[303] = code[304] = 0;
    code[305] = 0x0f;
    code[306] = 0x05;
    code[307] = 0xc3;
    memcpy(expected, code, sizeof(code));
    lpr_patch_scan_result_t scan;
    assert(lpr_patch_scan_syscalls(expected, sizeof(expected), 0, &scan) == 0);
    uint64_t patched = 999;
    const lpr_exec_image_t no_elf = { expected, sizeof(expected) };
    assert(lpr_exec_patch_syscalls(&no_elf, 0, code, sizeof(code), &patched) == 0);
    assert(patched == 1 && !memcmp(code, expected, sizeof(code)));

    unsigned char ambiguous[] = {0x06, 0x0f, 0x05, 0xc3};
    unsigned char original[sizeof(ambiguous)];
    memcpy(original, ambiguous, sizeof(original));
    assert(lpr_exec_patch_syscalls(&no_elf, 0, ambiguous, sizeof(ambiguous), &patched) == -8);
    assert(patched == 0 && !memcmp(ambiguous, original, sizeof(original)));

    for (int arg = 1; arg < argc; ++arg) {
        FILE *file = fopen(argv[arg], "rb");
        assert(file && !fseek(file, 0, SEEK_END));
        const long length = ftell(file);
        assert(length >= (long)sizeof(Elf64_Ehdr) && !fseek(file, 0, SEEK_SET));
        unsigned char *image = malloc((size_t)length);
        assert(image && fread(image, 1, (size_t)length, file) == (size_t)length);
        fclose(file);
        const Elf64_Ehdr *eh = (const void *)image;
        assert(!memcmp(eh->e_ident, ELFMAG, SELFMAG));
        assert(eh->e_shentsize == sizeof(Elf64_Shdr) && eh->e_shoff <= (uint64_t)length);
        assert(eh->e_shnum <= ((uint64_t)length - eh->e_shoff) / sizeof(Elf64_Shdr));
        const Elf64_Shdr *sections = (const void *)(image + eh->e_shoff);
        unsigned tested = 0;
        for (unsigned i = 0; i < eh->e_shnum; ++i) {
            const Elf64_Shdr *section = &sections[i];
            if (!(section->sh_flags & SHF_EXECINSTR) || !section->sh_size) continue;
            assert(section->sh_offset <= (uint64_t)length &&
                section->sh_size <= (uint64_t)length - section->sh_offset);
            unsigned char *actual = malloc(section->sh_size);
            unsigned char *oracle = malloc(section->sh_size);
            assert(actual && oracle);
            memcpy(actual, image + section->sh_offset, section->sh_size);
            memcpy(oracle, actual, section->sh_size);
            assert(lpr_patch_scan_syscalls(oracle, section->sh_size, 0, &scan) == 0);
            const lpr_exec_image_t file_image = { image, (uint64_t)length };
            assert(lpr_exec_patch_syscalls(&file_image, section->sh_offset, actual,
                                           section->sh_size, &patched) == 0);
            assert(patched == scan.patched_sites && !memcmp(actual, oracle, section->sh_size));
            printf("exec section %u: %llu syscall sites PASS\n", i, (unsigned long long)patched);
            ++tested;
            free(actual);
            free(oracle);
        }
        assert(tested);
        free(image);
    }
    puts("FileD exec scan: inline data fallback, ambiguous rejection and failure atomicity PASS");
}
