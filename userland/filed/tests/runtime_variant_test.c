/* SPDX-License-Identifier: MIT */
/* The note rules applied to the real built runtime: the name must match,
 * unknown flags and stray keys are refused, ISOLATED yields the key's gate. */
#include "../src/exec/linux_lpr/runtime_variant.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static lpr_exec_image_t load(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    assert(fseek(f, 0, SEEK_END) == 0);
    long size = ftell(f);
    assert(size > 0);
    rewind(f);
    lpr_exec_image_t image = {malloc((size_t)size), (uint64_t)size};
    assert(image.bytes && fread(image.bytes, 1, (size_t)size, f) == (size_t)size);
    fclose(f);
    return image;
}

static struct personality_lpr_note *note_of(lpr_exec_image_t *image)
{
    uint64_t offset = 0, size = 0;
    assert(lpr_exec_image_find_section(image, LPR_IMAGE_NOTE_SECTION, &offset, &size) == 0);
    assert(size == sizeof(struct personality_lpr_note));
    return (struct personality_lpr_note *)(void *)(image->bytes + offset);
}

static int apply(lpr_exec_image_t *image, const char *variant, lpr_exec_runtime_choice_t *choice)
{
    memset(choice, 0, sizeof(*choice));
    strcpy(choice->variant, variant);
    return lpr_exec_apply_runtime_note(image, choice);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    lpr_exec_image_t image = load(argv[1]);
    struct personality_lpr_note *note = note_of(&image);
    const struct personality_lpr_note original = *note;
    lpr_exec_runtime_choice_t choice;

    assert(strcmp(note->variant, "default") == 0);
    assert(apply(&image, "default", &choice) == 0 && !choice.gated);
    /* A file renamed to another variant's path is not that variant. */
    assert(apply(&image, "isolated", &choice) == -8);

    note->flags = PERSONALITY_LPR_NOTE_FLAG_ISOLATED;
    note->isolation_pkey = 15;
    assert(apply(&image, "default", &choice) == 0 && choice.gated);
    assert(choice.gate.mask == 3u << 30 && choice.gate.value == 0);
    note->isolation_pkey = 0;
    assert(apply(&image, "default", &choice) == -8);
    note->isolation_pkey = 16;
    assert(apply(&image, "default", &choice) == -8);

    *note = original;
    note->isolation_pkey = 1;  /* a key without ISOLATED is meaningless */
    assert(apply(&image, "default", &choice) == -8);
    *note = original;
    note->flags = 1ull << 63;
    assert(apply(&image, "default", &choice) == -8);
    *note = original;
    note->size = 80;
    assert(apply(&image, "default", &choice) == -8);
    *note = original;
    memset(note->variant, 'a', sizeof(note->variant));  /* unterminated */
    assert(apply(&image, "default", &choice) == -8);
    *note = original;
    note->magic ^= 1;
    assert(apply(&image, "default", &choice) == -8);

    /* A section header pointing at bytes no segment loads: a copy of the
     * same note there must still be refused. */
    *note = original;
    {
        unsigned char *b = image.bytes;
        uint64_t shoff = 0; uint16_t shentsize = 0, shnum = 0, shstrndx = 0;
        memcpy(&shoff, b + 40, 8); memcpy(&shentsize, b + 58, 2);
        memcpy(&shnum, b + 60, 2); memcpy(&shstrndx, b + 62, 2);
        uint64_t names = 0; memcpy(&names, b + shoff + (uint64_t)shstrndx * shentsize + 24, 8);
        unsigned char *header = NULL;
        uint64_t unloaded = 0, symtab_size = 0;
        for (uint16_t i = 0; i < shnum; ++i) {
            unsigned char *sh = b + shoff + (uint64_t)i * shentsize;
            uint32_t name = 0; memcpy(&name, sh, 4);
            if (!strcmp((char *)b + names + name, LPR_IMAGE_NOTE_SECTION)) header = sh;
            if (!strcmp((char *)b + names + name, ".symtab")) {
                memcpy(&unloaded, sh + 24, 8); memcpy(&symtab_size, sh + 32, 8);
            }
        }
        /* .symtab is file data no segment loads. */
        assert(header && unloaded && symtab_size >= sizeof(original));
        uint64_t saved = 0; memcpy(&saved, header + 24, 8);
        unsigned char tail[sizeof(original)];
        memcpy(tail, b + unloaded, sizeof(tail));
        memcpy(header + 24, &unloaded, 8);
        memcpy(b + unloaded, &original, sizeof(original));
        assert(apply(&image, "default", &choice) == -8);
        memcpy(b + unloaded, tail, sizeof(tail));
        memcpy(header + 24, &saved, 8);
        assert(apply(&image, "default", &choice) == 0);
    }

    /* No note section at all. */
    *note = original;
    uint64_t offset = 0, size = 0;
    assert(lpr_exec_image_find_section(&image, ".text", &offset, &size) == 0 && size);
    assert(lpr_exec_image_find_section(&image, ".lpr_not", &offset, &size) == -2);
    assert(lpr_exec_image_find_section(&image, ".lpr_note.x", &offset, &size) == -2);
    free(image.bytes);
    puts("filed LPR runtime variant note: PASS");
    return 0;
}
