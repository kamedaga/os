/* SPDX-License-Identifier: MIT */
/* Which LPR runtime image a Linux exec maps, and what that image requires of
 * its process. Kept apart from plan.c so the note rules are host-testable. */
#include "internal.h"
#include "runtime_variant.h"

#include <stdio.h>
#include <string.h>

#include "filed/storage.h"

/* The system default: one variant name, optionally followed by a newline.
 * A missing file selects LPR_IMAGE_RUNTIME_DEFAULT_VARIANT; any other read
 * failure or a malformed name fails the exec rather than guessing. */
static int lpr_exec_read_default_variant(filed_runtime_t *runtime,
                                         char out[FILED_EXEC_LPR_VARIANT_MAX_BYTES])
{
    uint64_t handle = 0;
    int status = filed_storage_open(runtime,
                                    0,
                                    LPR_IMAGE_RUNTIME_CONFIG_PATH,
                                    02000000 /* O_RDONLY|O_CLOEXEC */,
                                    0,
                                    0,
                                    &handle);
    if (status == -2) {
        memcpy(out, LPR_IMAGE_RUNTIME_DEFAULT_VARIANT, sizeof(LPR_IMAGE_RUNTIME_DEFAULT_VARIANT));
        return 0;
    }
    if (status)
        return status;
    /* Read with the requester's filesystem identity, like the runtime images
     * themselves: install it world-readable. Unreadable fails the exec. */
    char buffer[FILED_EXEC_LPR_VARIANT_MAX_BYTES + 1];
    size_t got = 0;
    status = filed_storage_pread(runtime, handle, 0, buffer, sizeof(buffer), &got);
    (void)filed_storage_close(runtime, handle);
    if (status)
        return status;
    if (got && buffer[got - 1] == '\n')
        --got;
    if (!filed_exec_lpr_variant_valid(buffer, got)) {
        fprintf(stderr, "[filed] linux-lpr: invalid %s\n", LPR_IMAGE_RUNTIME_CONFIG_PATH);
        return -22;
    }
    memcpy(out, buffer, got);
    out[got] = '\0';
    return 0;
}

/* Precedence: the request's explicit name (a native launcher's choice, or
 * the exec'ing LPR's own variant, which it always sends), then the system
 * default. Every enforcement property comes from the image's note, not from
 * the name; a gated process additionally cannot exec_from an image whose
 * gate differs (the kernel checks), so a variant can only be kept, never
 * downgraded, across execve. EXEC_PATH creates a new, independent process
 * and has no such floor: it is for native launchers, and an isolated
 * runtime must never issue it on behalf of its guest (the guest itself
 * cannot reach filed without passing that runtime's gate). */
int lpr_exec_choose_runtime(filed_runtime_t *runtime,
                            const filed_exec_path_t *request,
                            lpr_exec_runtime_choice_t *choice)
{
    memset(choice, 0, sizeof(*choice));
    if (!filed_exec_string_ref_empty(request->lpr_variant)) {
        const char *name = filed_exec_string(request, request->lpr_variant);
        if (!name || !filed_exec_lpr_variant_valid(name, request->lpr_variant.length - 1))
            return -22;
        memcpy(choice->variant, name, (size_t)request->lpr_variant.length);
    } else {
        const int status = lpr_exec_read_default_variant(runtime, choice->variant);
        if (status)
            return status;
    }
    snprintf(choice->path,
             sizeof(choice->path),
             "%s%s%s",
             LPR_IMAGE_RUNTIME_DIR,
             choice->variant,
             LPR_IMAGE_RUNTIME_SUFFIX);
    return 0;
}

/* The note filed checks must be the bytes the runtime reads at run time
 * (lpr_personality_note): inside a loaded, non-writable segment's file
 * image, not just wherever a section header points. */
static int note_is_loaded_readonly(const lpr_exec_image_t *image, uint64_t offset, uint64_t size)
{
    const unsigned char *bytes = image->bytes;
    const uint64_t e_phoff = lpr_exec_rd64(bytes + 32);
    const uint16_t e_phentsize = lpr_exec_rd16(bytes + 54);
    const uint16_t e_phnum = lpr_exec_rd16(bytes + 56);
    if (e_phentsize < 56 || e_phoff > image->size ||
        (uint64_t)e_phentsize * e_phnum > image->size - e_phoff)
        return 0;
    for (uint16_t i = 0; i < e_phnum; ++i) {
        const unsigned char *ph = bytes + e_phoff + (uint64_t)i * e_phentsize;
        const uint32_t p_type = lpr_exec_rd32(ph);
        const uint32_t p_flags = lpr_exec_rd32(ph + 4);
        const uint64_t p_offset = lpr_exec_rd64(ph + 8);
        const uint64_t p_filesz = lpr_exec_rd64(ph + 32);
        if (p_type != 1u /* PT_LOAD */ || (p_flags & 2u /* PF_W */))
            continue;
        if (offset >= p_offset && size <= p_filesz && offset - p_offset <= p_filesz - size)
            return 1;
    }
    return 0;
}

/* The note is the image's own declaration; a missing or inconsistent note
 * is not a runtime this launcher knows how to enforce. */
int lpr_exec_apply_runtime_note(const lpr_exec_image_t *image, lpr_exec_runtime_choice_t *choice)
{
    uint64_t offset = 0, size = 0;
    int status = lpr_exec_image_find_section(image, LPR_IMAGE_NOTE_SECTION, &offset, &size);
    if (status)
        return status == -2 ? -8 : status;
    struct personality_lpr_note note;
    if (size != sizeof(note) || !note_is_loaded_readonly(image, offset, size))
        return -8;
    memcpy(&note, image->bytes + offset, sizeof(note));
    if (note.magic != PERSONALITY_LPR_NOTE_MAGIC || note.size != sizeof(note) ||
        note.personality_id != PERSONALITY_ID_LINUX ||
        (note.flags & ~PERSONALITY_LPR_NOTE_KNOWN_FLAGS) != 0 ||
        memchr(note.variant, 0, sizeof(note.variant)) == NULL ||
        strcmp(note.variant, choice->variant) != 0)
        return -8;
    if (note.flags & PERSONALITY_LPR_NOTE_FLAG_ISOLATED) {
        if (note.isolation_pkey == 0 || note.isolation_pkey > 15)
            return -8;
        /* SYSCALL is admitted only while the runtime's key is fully open
         * (AD and WD clear), i.e. from inside the runtime's gates. */
        choice->gate.mask = 3u << (2u * (unsigned)note.isolation_pkey);
        choice->gate.value = 0;
        choice->pkey = note.isolation_pkey;
        choice->gated = 1;
    } else if (note.isolation_pkey != 0) {
        return -8;
    }
    return 0;
}
