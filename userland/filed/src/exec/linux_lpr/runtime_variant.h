/* SPDX-License-Identifier: MIT */
#pragma once

#include "internal.h"
#include "filed/payload.h"
#include "pacha/ipc.h"

_Static_assert(PERSONALITY_LPR_VARIANT_BYTES == FILED_EXEC_LPR_VARIANT_MAX_BYTES,
               "note and wire variant names have one size");

typedef struct lpr_exec_runtime_choice {
    char variant[FILED_EXEC_LPR_VARIANT_MAX_BYTES];
    char path[sizeof(LPR_IMAGE_RUNTIME_DIR) + FILED_EXEC_LPR_VARIANT_MAX_BYTES +
              sizeof(LPR_IMAGE_RUNTIME_SUFFIX)];
    struct pacha_process_pkru_gate gate;
    /* Isolated runtime: load at LPR_ISOLATION_WINDOW_BASE and tag every
     * runtime mapping (and the zpoline page) with pkey. 0 when ungated. */
    uint64_t pkey;
    int gated;
} lpr_exec_runtime_choice_t;

int lpr_exec_choose_runtime(filed_runtime_t *runtime,
                            const filed_exec_path_t *request,
                            lpr_exec_runtime_choice_t *choice);
/* choice->variant must already be set; fills the gate from the note. */
int lpr_exec_apply_runtime_note(const lpr_exec_image_t *image, lpr_exec_runtime_choice_t *choice);
