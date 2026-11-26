/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Single-threaded supervisor owns immutable exec snapshots. Fork shares one
 * reference; successful exec swaps it, cancellation and exit release it. */
struct lprs_environment {
    size_t references;
    size_t bytes;
    unsigned char data[];
};

static void lprs_environment_drop(struct lprs_environment **slot)
{
    struct lprs_environment *environment = *slot;
    *slot = NULL;
    if (environment && !--environment->references) free(environment);
}

static int lprs_environment_copy(const void *data, size_t bytes,
    struct lprs_environment **out)
{
    *out = NULL;
    if (!bytes) return 0;
    if (!data || bytes > LPRS_ENVIRON_MAX_BYTES) return PACHA_STATUS_EINVAL;
    struct lprs_environment *environment = malloc(sizeof(*environment) + bytes);
    if (!environment) return PACHA_STATUS_ENOMEM;
    environment->references = 1;
    environment->bytes = bytes;
    memcpy(environment->data, data, bytes);
    /* Validate the owned copy, not mutable memory supplied by a client. */
    if (environment->data[bytes - 1] != 0) {
        free(environment);
        return PACHA_STATUS_EINVAL;
    }
    *out = environment;
    return 0;
}
